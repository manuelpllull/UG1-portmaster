// The display device on Linux (PortMaster): SDL 2 and OpenGL ES 2.0, in place of the Vita's GXM device. The same
// interface (platform/gxm.h) and frame model (platform/render.h).
//
// Threads. The game thread records Direct3D frames into slots and writes resources; the render thread owns the GL
// context, uploads what changed, draws each frame into its back buffer texture and shows that on the display (the
// window rectangle of its size, black around it), through the gamma table. GL reads vertex and index data of client
// memory when a draw is issued, so a frame is complete for the game thread as soon as its draws are issued.
//
// Coordinates. Render targets hold Direct3D row 0 first: the programs negate y (gles_shaders.cpp), so viewports
// and texture coordinates keep their Direct3D values and the present flips the image once. Clockwise in Direct3D
// is counter-clockwise for GL there.
//
// Textures. GLES has no S3TC on these GPUs: BC1 becomes RGB565 (opaque) or RGBA5551, BC2 and ARGB8888 RGBA8. A
// texture keeps its Direct3D bytes (the CPU copy reads and copies use), and the render thread decodes and uploads a
// texture whose writes changed before a draw reads it.

#include <platform/gxm.h>
#include <platform/config.h>
#include <platform/cores.h>
#include <platform/ime.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <platform/sync.h>
#include <platform/texture.h>
#include <platform/time.h>
#include "gles_api.h"
#include "gles_shaders.h"
#include <SDL.h>
#include <SDL_egl.h>
#include <dlfcn.h>
#include <algorithm>
#include <memory>
#include <cstddef>
#include <mutex>
#include <cmath>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <thread>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pf {

namespace gles {

Api gl;

bool Api::load()
{
#define NFSU_GL_LOAD(name, NAME)                                                                 \
    name = reinterpret_cast<PFNGL##NAME##PROC>(SDL_GL_GetProcAddress("gl" #name));              \
    if (!name)                                                                                   \
    {                                                                                            \
        logError("gles: gl%s is missing", #name);                                                \
        return false;                                                                            \
    }
    NFSU_GL_FUNCTIONS(NFSU_GL_LOAD)
#undef NFSU_GL_LOAD
    const char* extensions = reinterpret_cast<const char*>(GetString(GL_EXTENSIONS));
    if (extensions && strstr(extensions, "GL_EXT_discard_framebuffer"))
        DiscardFramebufferEXT = reinterpret_cast<decltype(DiscardFramebufferEXT)>(
            SDL_GL_GetProcAddress("glDiscardFramebufferEXT"));
    const char* version = reinterpret_cast<const char*>(GetString(GL_VERSION));
    if (version && strstr(version, "OpenGL ES 3"))
    {
        BindBufferRange = reinterpret_cast<decltype(BindBufferRange)>(SDL_GL_GetProcAddress("glBindBufferRange"));
        GetUniformBlockIndex = reinterpret_cast<decltype(GetUniformBlockIndex)>(
            SDL_GL_GetProcAddress("glGetUniformBlockIndex"));
        UniformBlockBinding = reinterpret_cast<decltype(UniformBlockBinding)>(
            SDL_GL_GetProcAddress("glUniformBlockBinding"));
#define NFSU_GL_LOAD_OPTIONAL(name) name = reinterpret_cast<decltype(name)>(SDL_GL_GetProcAddress("gl" #name));
        NFSU_GL_LOAD_OPTIONAL(FenceSync)
        NFSU_GL_LOAD_OPTIONAL(WaitSync)
        NFSU_GL_LOAD_OPTIONAL(ClientWaitSync)
        NFSU_GL_LOAD_OPTIONAL(DeleteSync)
        NFSU_GL_LOAD_OPTIONAL(BlitFramebuffer)
        NFSU_GL_LOAD_OPTIONAL(GenSamplers)
        NFSU_GL_LOAD_OPTIONAL(DeleteSamplers)
        NFSU_GL_LOAD_OPTIONAL(BindSampler)
        NFSU_GL_LOAD_OPTIONAL(SamplerParameteri)
        NFSU_GL_LOAD_OPTIONAL(GenVertexArrays)
        NFSU_GL_LOAD_OPTIONAL(BindVertexArray)
        NFSU_GL_LOAD_OPTIONAL(DeleteVertexArrays)
        NFSU_GL_LOAD_OPTIONAL(GetProgramBinary)
        NFSU_GL_LOAD_OPTIONAL(ProgramBinary)
        NFSU_GL_LOAD_OPTIONAL(ProgramParameteri)
#undef NFSU_GL_LOAD_OPTIONAL
        // Base vertex draws: core in ES 3.2, else an extension (a pointer for a missing function can be non-null).
        const char* name = strstr(version, "OpenGL ES 3.2") ? "glDrawElementsBaseVertex"
                         : extensions && strstr(extensions, "GL_EXT_draw_elements_base_vertex")
                             ? "glDrawElementsBaseVertexEXT"
                         : extensions && strstr(extensions, "GL_OES_draw_elements_base_vertex")
                             ? "glDrawElementsBaseVertexOES" : nullptr;
        if (name)
            DrawElementsBaseVertex = reinterpret_cast<decltype(DrawElementsBaseVertex)>(SDL_GL_GetProcAddress(name));
    }
    return true;
}

}

namespace gxm {

// The GL entry points of the calling thread: the real ones, or (gles_split, on the planning thread) ones that record
// the calls for the render thread to replay.
thread_local gles::Api* t_gl = &gles::gl;
#define gl (*t_gl)

void Rect::unite(const Rect& r)
{
    if (r.empty())
        return;
    if (empty())
    {
        *this = r;
        return;
    }
    x0 = r.x0 < x0 ? r.x0 : x0;
    y0 = r.y0 < y0 ? r.y0 : y0;
    x1 = r.x1 > x1 ? r.x1 : x1;
    y1 = r.y1 > y1 ? r.y1 : y1;
}

namespace
{

// The display: the screen's size once the device is initialised.
std::atomic<uint32_t> s_displayWidth{640}, s_displayHeight{480};

const uint32_t Slots            = 3;
const uint32_t SlotVertexBytes  = 4 * 1024 * 1024;
const uint32_t SlotDraws        = 16384;
const uint32_t SlotConstants    = 512 * 1024;      // floats
const uint32_t SlotScenes       = 128;
const uint32_t SlotViewports    = 512;
const uint32_t WindowStride     = MaxWindowWidth;  // pixels per row of the front image
const GLenum   TextureMaxLevel  = 0x813D;           // GL_TEXTURE_MAX_LEVEL (ES 3)
const GLenum   Depth24          = 0x81A6;           // GL_DEPTH_COMPONENT24_OES

uint32_t alignUp(uint32_t value, uint32_t alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

bool powerOfTwo(uint32_t v)
{
    return v && !(v & (v - 1));
}

GLenum blendFactor(uint8_t factor)
{
    switch (factor)
    {
    case 1:  return GL_ZERO;
    case 3:  return GL_SRC_COLOR;
    case 4:  return GL_ONE_MINUS_SRC_COLOR;
    case 5:  return GL_SRC_ALPHA;
    case 6:  return GL_ONE_MINUS_SRC_ALPHA;
    case 7:  return GL_DST_ALPHA;
    case 8:  return GL_ONE_MINUS_DST_ALPHA;
    case 9:  return GL_DST_COLOR;
    case 10: return GL_ONE_MINUS_DST_COLOR;
    case 11: return GL_SRC_ALPHA_SATURATE;
    default: return GL_ONE;     // ONE (the layer resolves BLENDFACTOR, INVBLENDFACTOR)
    }
}

// The alpha channel reads the alpha of a colour factor, as in Direct3D.
GLenum alphaFactor(GLenum factor)
{
    switch (factor)
    {
    case GL_SRC_COLOR:              return GL_SRC_ALPHA;
    case GL_ONE_MINUS_SRC_COLOR:    return GL_ONE_MINUS_SRC_ALPHA;
    case GL_DST_COLOR:              return GL_DST_ALPHA;
    case GL_ONE_MINUS_DST_COLOR:    return GL_ONE_MINUS_DST_ALPHA;
    case GL_SRC_ALPHA_SATURATE:     return GL_ONE;
    default:                        return factor;
    }
}

GLenum primitiveMode(uint8_t primitive)
{
    return primitive == render::PrimitiveStrip ? GL_TRIANGLE_STRIP
         : primitive == render::PrimitiveFan ? GL_TRIANGLE_FAN : GL_TRIANGLES;
}

// Program variant: 0 plain, 1 alpha test, 2.. blend factor outputs.
uint32_t variant(const render::DrawState& state)
{
    return state.factorOutput ? 1u + state.factorOutput : state.alphaTest ? 1u : 0u;
}

void attributeFormat(uint8_t type, GLint* size, GLenum* glType, GLboolean* normalized)
{
    *normalized = GL_FALSE;
    switch (type)
    {
    case render::TypeFloat1:  *size = 1; *glType = GL_FLOAT; break;
    case render::TypeFloat2:  *size = 2; *glType = GL_FLOAT; break;
    case render::TypeFloat3:  *size = 3; *glType = GL_FLOAT; break;
    case render::TypeColor:
    case render::TypeUByte4N: *size = 4; *glType = GL_UNSIGNED_BYTE; *normalized = GL_TRUE; break;
    case render::TypeUByte4:  *size = 4; *glType = GL_UNSIGNED_BYTE; break;
    case render::TypeShort2:  *size = 2; *glType = GL_SHORT; break;
    case render::TypeShort4:  *size = 4; *glType = GL_SHORT; break;
    default:                  *size = 4; *glType = GL_FLOAT; break;
    }
}

struct Texture : render::TextureStorage
{
    // Direct3D bytes of every face's levels, rows packed (not for targets).
    std::vector<uint8_t>    source;
    uint32_t                faceBytes = 0;
    uint32_t                levelOffsets[16] = {};
    std::atomic<uint32_t>   writes{0};
    // Render thread.
    GLuint                  name = 0;
    uint32_t                uploaded = 0;           // writes uploaded
    GLenum                  format = 0, type = 0;   // of the uploaded levels
    bool                    mipComplete = false;    // every level down to 1x1
    render::Sampler         applied = { 0xff, 0xff, 0xff, 0xff };
    // gles_pipeline: a target the second context writes keeps 4 versions (versions[0] mirrors name when versioned),
    // each with the frame that last wrote it.
    static constexpr uint32_t VersionCount = 4;
    std::atomic<bool>       versioned{false};
    GLuint                  versions[VersionCount] = {};
    std::atomic<uint32_t>   written[VersionCount] = {};
    std::atomic<bool>       mainOwned{false};
    // gles_split (planning thread): the frame whose plan already asked for its upload.
    uint32_t                splitFrame = ~0u;
    // gles_early: queued once, at its first write (earlySeen); in the queue (earlyMutex); the time of its last write
    // (SDL ticks), so the render thread takes it once its writes have stopped.
    std::atomic<bool>       earlySeen{false};
    bool                    earlyQueued = false;
    std::atomic<uint32_t>   lastWriteMs{0};
};

struct Depth : render::DepthStorage
{
    GLuint name = 0;    // render thread (mainCtx)
    GLuint auxName = 0; // second context (auxCtx when gles_pipeline is on)
};

struct Buffer : render::BufferStorage
{
    // Render thread (gles_vbo / gles_static): its GL buffer, the writes it holds, and a 1-entry inline VAO cache
    // per context (0 = mainCtx, 1 = auxCtx).
    GLuint      name = 0;
    uint32_t    uploaded = ~0u;
    struct CachedVao
    {
        GLuint      vao = 0, ibName = 0;
        uint32_t    layoutInputs = 0, vbWrites = 0, ibWrites = 0, gen = 0;
    }           cachedVao[2];
    // gles_early: in the queue (earlyMutex), and when it was made (SDL ticks).
    bool        earlyQueued = false;
    uint32_t    createdMs = 0;
};

const GLenum UniformBuffer          = 0x8A11;   // GL_UNIFORM_BUFFER (ES 3)
const GLenum ReadFramebuffer        = 0x8CA8;   // GL_READ_FRAMEBUFFER (ES 3)
const GLenum DrawFramebuffer        = 0x8CA9;   // GL_DRAW_FRAMEBUFFER
const GLenum SyncGpuCommandsComplete = 0x9117;  // GL_SYNC_GPU_COMMANDS_COMPLETE
const GLenum ProgramBinaryRetrievableHint = 0x8257;
const GLenum ProgramBinaryLength    = 0x8741;
const GLenum NumProgramBinaryFormats = 0x87FE;
const GLenum AlreadySignaled        = 0x911A;   // glClientWaitSync results
const GLenum TimeoutExpired         = 0x911B;
const GLenum ConditionSatisfied     = 0x911C;
const GLenum WaitFailed             = 0x911D;
const GLbitfield SyncFlushCommands  = 0x00000001;  // GL_SYNC_FLUSH_COMMANDS_BIT
const GLenum UniformBufferAlignment = 0x8A34;   // GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT
const GLuint InvalidIndex           = 0xFFFFFFFFu;
const uint32_t ZeroBlockFloats      = 512;      // a block of zeros for draws without constants (largest: 324)

struct Pending
{
    int         kind;       // 0 texture, 1 depth, 2 buffer
    void*       object;
    uint32_t    after;      // freed once this frame is finished
};

struct Slot
{
    render::Frame                   frame = {};
    std::vector<render::Scene>      scenes;
    std::vector<render::DrawCall>   draws;
    std::vector<render::Viewport>   viewports;
    std::vector<float>              constants;
    uint8_t*                        vertices = nullptr;
    bool                            inFlight = false;   // Impl::lock
    uint32_t                        vblanks = 1;
    Texture*                        offscreen = nullptr;    // the back buffer
    struct StaticRef
    {
        Buffer*     vb = nullptr;
        Buffer*     ib = nullptr;
        uint32_t    vbOff = 0, ibOff = 0;
    };
    std::vector<StaticRef>          staticRefs;         // resolved on aux/preresolve when gles_pipeline && gles_static
    std::atomic<bool>               preResolved{false};
};

// A linked program pair and what the draws set in it.
struct Program
{
    struct ActiveField
    {
        GLint       loc;
        uint16_t    offset;
        uint16_t    count;
    };
    GLuint      id = 0;
    bool        ok = false;
    GLint       pixel = -1;
    GLint       vertexFields[16];
    GLint       fragmentFields[8];
    ActiveField activeVertexFields[16];
    ActiveField activeFragmentFields[8];
    uint8_t     activeVertexCount = 0;
    uint8_t     activeFragmentCount = 0;
    uint16_t    attributes = 0;         // usages the program reads
    uint8_t     lastLayout = 0xff;
    uint16_t    lastLayoutArrays = 0;
    // Last uploaded: frame index and constant offsets, viewport.
    uint32_t    frame = 0, vertexConstants = ~0u, fragmentConstants = ~0u;
    uint32_t    viewportFrame = 0;
    uint16_t    viewport = 0xffff;
    // The values each field last received (glUniform4fv only for fields whose values changed); empty until the
    // first upload.
    std::vector<float> vertexValues, fragmentValues;
    // gles_split: a planning thread's program (its uniform shadows above) and, once the render thread linked it, the
    // render thread's program of the same pair.
    uint8_t     splitVertex = 0, splitFragment = 0;
    uint32_t    splitVariant = 0;
    Program*    real = nullptr;
};

struct Framebuffer
{
    GLuint      color;      // texture name
    uint8_t     face;
    GLuint      depth;      // renderbuffer name, 0 for none
    GLuint      id;
    GLuint      ownDepth;   // a depth of the colour's size, when the shared one has another size
};

// ---- gles_split: GL calls recorded on the planning thread, replayed on the render thread ---------------------------

enum SplitOp : uint32_t
{
    SpNextBlock, SpEnd,
    // GL calls as they are.
    SpViewport, SpEnable, SpDisable, SpBlendFuncSeparate, SpColorMask, SpDepthMask, SpDepthFunc, SpFrontFace,
    SpActiveTexture, SpBindBuffer, SpEnableArray, SpDisableArray, SpDepthRangef, SpVertexAttribPointer,
    SpVertexAttrib4f, SpDrawElements, SpDrawArrays, SpClearDepthf, SpClear, SpDiscard,
    // Resolved by the render thread: GL objects it owns or makes at first use.
    SpProgram,          // Program* (the planner's)
    SpUniform,          // kind (0 vertex, 1 fragment), field, vec4 count, floats
    SpPixel,            // 1/width, 1/height for uPixel
    SpTexture,          // target, Texture* (null: the black texture of the target)
    SpSampler,          // unit, sampler key (~0u: none)
    SpPrepareTexture,   // Texture*: its GL object and pending uploads (binds unit 0)
    SpTarget,           // Texture* colour, face, Depth*, width, height: made if needed and bound
    SpUpload,           // Staged*: a texture's levels decoded on the helper, handed to GL (binds unit 0)
    SpStaticDraw        // gles_static: vertex Buffer*, index Buffer*, layout | inputs << 8, mode, count, index byte
                        // offset, base vertex, indexed: through the buffers' vertex array object
};

const uint32_t SplitBlockWords = 1u << 16;
const uint32_t PointerWords = sizeof(void*) / 4;

// One frame's plan, in blocks that never move (the render thread reads while the planner writes).
struct SplitStream
{
    std::vector<std::unique_ptr<uint32_t[]>> blocks;
    uint32_t                block = 0, pos = 0;     // planner
    std::atomic<uint32_t>   committed{0};           // block * SplitBlockWords + pos the render thread may read

    void reset()
    {
        block = pos = 0;
        if (blocks.empty())
            blocks.emplace_back(new uint32_t[SplitBlockWords]);
        committed.store(0, std::memory_order_release);
    }
    uint32_t* reserve(uint32_t words)
    {
        if (pos + words + 1 > SplitBlockWords)
        {
            blocks[block][pos] = SpNextBlock;
            ++block;
            pos = 0;
            if (block == blocks.size())
                blocks.emplace_back(new uint32_t[SplitBlockWords]);
        }
        uint32_t* w = blocks[block].get() + pos;
        pos += words;
        return w;
    }
    uint32_t written() const { return block * SplitBlockWords + pos; }
};

thread_local SplitStream* t_split = nullptr;

template <typename T>
uint32_t word(T v)
{
    static_assert(sizeof(T) == 4, "one word");
    uint32_t w;
    memcpy(&w, &v, 4);
    return w;
}
template <typename T>
T fromWord(uint32_t w)
{
    T v;
    memcpy(&v, &w, 4);
    return v;
}
void putPointer(uint32_t* w, const void* p) { memcpy(w, &p, sizeof(p)); }
const void* getPointer(const uint32_t* r)
{
    const void* p;
    memcpy(&p, r, sizeof(p));
    return p;
}

void GL_APIENTRY spViewport(GLint x, GLint y, GLsizei w, GLsizei h)
{
    uint32_t* o = t_split->reserve(5);
    o[0] = SpViewport; o[1] = word(x); o[2] = word(y); o[3] = word(w); o[4] = word(h);
}
void GL_APIENTRY spEnable(GLenum c) { uint32_t* o = t_split->reserve(2); o[0] = SpEnable; o[1] = c; }
void GL_APIENTRY spDisable(GLenum c) { uint32_t* o = t_split->reserve(2); o[0] = SpDisable; o[1] = c; }
void GL_APIENTRY spBlendFuncSeparate(GLenum a, GLenum b, GLenum c, GLenum d)
{
    uint32_t* o = t_split->reserve(5);
    o[0] = SpBlendFuncSeparate; o[1] = a; o[2] = b; o[3] = c; o[4] = d;
}
void GL_APIENTRY spColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a)
{
    uint32_t* o = t_split->reserve(2);
    o[0] = SpColorMask; o[1] = uint32_t(r ? 1 : 0) | uint32_t(g ? 2 : 0) | uint32_t(b ? 4 : 0) | uint32_t(a ? 8 : 0);
}
void GL_APIENTRY spDepthMask(GLboolean m) { uint32_t* o = t_split->reserve(2); o[0] = SpDepthMask; o[1] = m ? 1 : 0; }
void GL_APIENTRY spDepthFunc(GLenum f) { uint32_t* o = t_split->reserve(2); o[0] = SpDepthFunc; o[1] = f; }
void GL_APIENTRY spFrontFace(GLenum f) { uint32_t* o = t_split->reserve(2); o[0] = SpFrontFace; o[1] = f; }
void GL_APIENTRY spActiveTexture(GLenum t) { uint32_t* o = t_split->reserve(2); o[0] = SpActiveTexture; o[1] = t; }
void GL_APIENTRY spBindBuffer(GLenum t, GLuint b)
{
    uint32_t* o = t_split->reserve(3);
    o[0] = SpBindBuffer; o[1] = t; o[2] = b;
}
void GL_APIENTRY spEnableVertexAttribArray(GLuint i) { uint32_t* o = t_split->reserve(2); o[0] = SpEnableArray; o[1] = i; }
void GL_APIENTRY spDisableVertexAttribArray(GLuint i) { uint32_t* o = t_split->reserve(2); o[0] = SpDisableArray; o[1] = i; }
void GL_APIENTRY spDepthRangef(GLfloat n, GLfloat f)
{
    uint32_t* o = t_split->reserve(3);
    o[0] = SpDepthRangef; o[1] = word(n); o[2] = word(f);
}
void GL_APIENTRY spVertexAttribPointer(GLuint i, GLint size, GLenum type, GLboolean normalized, GLsizei stride,
                                       const void* pointer)
{
    uint32_t* o = t_split->reserve(6 + PointerWords);
    o[0] = SpVertexAttribPointer; o[1] = i; o[2] = word(size); o[3] = type; o[4] = normalized ? 1 : 0;
    o[5] = word(stride);
    putPointer(o + 6, pointer);
}
void GL_APIENTRY spVertexAttrib4f(GLuint i, GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
    uint32_t* o = t_split->reserve(6);
    o[0] = SpVertexAttrib4f; o[1] = i; o[2] = word(x); o[3] = word(y); o[4] = word(z); o[5] = word(w);
}
void GL_APIENTRY spDrawElements(GLenum mode, GLsizei count, GLenum type, const void* indices)
{
    uint32_t* o = t_split->reserve(4 + PointerWords);
    o[0] = SpDrawElements; o[1] = mode; o[2] = word(count); o[3] = type;
    putPointer(o + 4, indices);
}
void GL_APIENTRY spDrawArrays(GLenum mode, GLint first, GLsizei count)
{
    uint32_t* o = t_split->reserve(4);
    o[0] = SpDrawArrays; o[1] = mode; o[2] = word(first); o[3] = word(count);
}
void GL_APIENTRY spClearDepthf(GLfloat d) { uint32_t* o = t_split->reserve(2); o[0] = SpClearDepthf; o[1] = word(d); }
void GL_APIENTRY spClear(GLbitfield m) { uint32_t* o = t_split->reserve(2); o[0] = SpClear; o[1] = m; }
void GL_APIENTRY spDiscard(GLenum target, GLsizei count, const GLenum* attachments)
{
    const uint32_t n = count > 0 && count <= 4 ? uint32_t(count) : 0;
    uint32_t* o = t_split->reserve(3 + n);
    o[0] = SpDiscard; o[1] = target; o[2] = n;
    for (uint32_t i = 0; i < n; ++i)
        o[3 + i] = attachments[i];
}

// The planning thread's GL: the calls of the draw path recorded; any other entry point is null.
gles::Api splitApi()
{
    gles::Api a;
    a.Viewport = spViewport;
    a.Enable = spEnable;
    a.Disable = spDisable;
    a.BlendFuncSeparate = spBlendFuncSeparate;
    a.ColorMask = spColorMask;
    a.DepthMask = spDepthMask;
    a.DepthFunc = spDepthFunc;
    a.FrontFace = spFrontFace;
    a.ActiveTexture = spActiveTexture;
    a.BindBuffer = spBindBuffer;
    a.EnableVertexAttribArray = spEnableVertexAttribArray;
    a.DisableVertexAttribArray = spDisableVertexAttribArray;
    a.DepthRangef = spDepthRangef;
    a.VertexAttribPointer = spVertexAttribPointer;
    a.VertexAttrib4f = spVertexAttrib4f;
    a.DrawElements = spDrawElements;
    a.DrawArrays = spDrawArrays;
    a.ClearDepthf = spClearDepthf;
    a.Clear = spClear;
    a.DiscardFramebufferEXT = gl.DiscardFramebufferEXT ? spDiscard : nullptr;   // called on the render thread
    return a;
}

}

uint32_t displayWidth()
{
    return s_displayWidth.load(std::memory_order_relaxed);
}

uint32_t displayHeight()
{
    return s_displayHeight.load(std::memory_order_relaxed);
}

struct Device::Impl
{
    SDL_Window*             window = nullptr;
    SDL_GLContext           context = nullptr;
    Thread*                 thread = nullptr;
    Mutex                   lock{"gles_jobs", false};
    CondVar                 wake{"gles_wake", lock};        // render thread: a job or stop
    CondVar                 slotFree{"gles_slot", lock};    // game thread: a frame slot finished
    bool                    running = false;
    int                     started = 0;                    // 1 ready, -1 failed (lock)

    // Jobs: Direct3D frames in order, or a present of the front image.
    render::Frame*          jobs[Slots] = {};
    uint32_t                jobFirst = 0, jobCount = 0;
    struct Present
    {
        uint32_t    width, height;
        Rect        area;
    };
    bool                    pending = false;
    Present                 pendingPresent = {};
    Rect                    layerValid = {};
    Present                 shown = {};

    // Front image: master copy (layerLock) and its GL copy (render thread).
    LwMutex                 layerLock{"gles_layer"};
    std::vector<uint16_t>   layerMaster;
    uint32_t                layerWidth = 0, layerHeight = 0;
    Rect                    layerStale = {};
    GLuint                  layerTexture = 0;
    std::atomic<uint32_t>   gammaBits{0x3f800000};

    // Frames and resources (game thread, except where noted).
    Slot                    slots[Slots];
    uint32_t                lastIndex = 0;
    std::atomic<uint32_t>   completed{0};
    std::vector<Pending>    releases;
    Mutex                   garbageLock{"gles_garbage", false};
    std::vector<GLuint>     garbageTextures, garbageRenderbuffers, garbageBuffers;
    // Game buffers by address, for the draws' vertex and index pointers (gles_vbo).
    LwMutex                 buffersLock{"gles_buffers"};
    std::map<uintptr_t, Buffer*> buffers;

    // Render thread.
    bool                    es3 = false;
    // gles_vbo: vertex and index data in GL buffers (the frame's arena uploaded once per frame, game buffers when
    // written); gles_ubo: constants in uniform buffers (uploaded once per frame). Settings read by init, resolved
    // against the context by initGl.
    bool                    vbo = false, ubo = false;
    // What each vertex input location was last given (glVertexAttribPointer), and whether its constant value is
    // (0, 0, 0, 1) (glVertexAttrib4f; it keeps that while an array is enabled).
    struct Input
    {
        const void* pointer = nullptr;
        GLuint      buffer = ~0u;
        GLint       size = 0;
        GLenum      type = 0;
        GLboolean   normalized = 0;
        GLsizei     stride = -1;
    };
    GLuint                  arenaBuffers[Slots] = {}, constantBuffers[Slots] = {};
    const uint8_t*          arenaBase = nullptr;
    uint32_t                arenaBytes = 0;
    GLuint                  arenaName = 0, constantName = 0;
    Buffer*                 lastBuffer = nullptr;
    GLint                   uboAlign = 16;
    std::vector<float>      staging;                        // the frame's constant blocks, aligned
    std::unordered_map<uint64_t, uint32_t> staged;          // offset << 16 | floats -> byte offset in staging
    uint32_t                boundBlock[2] = { ~0u, ~0u };   // byte offsets bound to blocks 0 (vertex), 1 (fragment)
    bool                    depth24 = false;
    uint32_t                swapInterval = 0;
    Texture*                black = nullptr;
    GLuint                  blackCube = 0;
    GLuint                  vertexShaders[render::VpCount] = {};
    // world_batch_test (stage 1 of docs/ROUTE_B_PLAN.md, a measurement): a scene's opaque static world_v and
    // worldreflect_v draws of one material drawn as one, their vertices transformed to clip space on the CPU.
    bool                    worldBatchTest = false;
    // gles_draw_analysis (with timing_log): the merge, batching and static-world counters (countMerges). They cost
    // ~2 fps on the RG34XX, so they are off in the benchmarks.
    bool                    drawAnalysis = false;
    GLuint                  clipShaders[render::VpCount] = {};
    const float*            clipPositions = nullptr;    // set during a merged draw: clip-space positions, float4
    std::vector<float>      batchPositions;
    std::vector<uint8_t>    batchVertices;
    std::vector<uint16_t>   batchIndices;
    struct BatchStats
    {
        uint32_t frames = 0, candidates = 0, groups = 0, merged = 0, glDraws = 0, vertices = 0;
        uint64_t cpuUs = 0, drawUs = 0;
    }                       batchStats;
    void drawSceneBatched(render::Frame& frame, const render::Scene& scene);

    // gles_split: a helper core resolves and plans each frame's GL calls (the draw path's state checks, constant
    // compares, bindings) into a stream; the render thread replays them as they come, making programs, targets and
    // uploads at first use. On by default.
    bool                    split = false;
    Thread*                 splitThread = nullptr;
    Mutex                   splitMutex{"gles_split", false};
    CondVar                 splitStart{"gles_split_start", splitMutex};      // planner: a frame or stop
    CondVar                 splitProgress{"gles_split_progress", splitMutex};// render thread: more of the plan
    render::Frame*          splitFrame = nullptr;                             // the frame to plan (splitMutex)
    // Frames submitted and not yet resolved (splitMutex): the planner resolves them as they come, while the render
    // thread replays the frame before, so a plan can start at once.
    std::vector<render::Frame*> splitResolveQueue;
    // Texture uploads decoded on the helper ahead of their frame (after its resolve), per frame slot: the render
    // thread only hands the decoded levels to GL (SpUpload). Freed when the slot's next frame is resolved.
    struct Staged
    {
        Texture*                t = nullptr;
        uint32_t                writes = 0;
        GLenum                  format = 0, type = 0;
        std::vector<uint8_t>    data;
        uint32_t                offsets[6 * 16] = {};
    };
    std::vector<std::unique_ptr<Staged>>        splitStaged[Slots];
    std::unordered_map<const Texture*, Staged*> splitStagedOf[Slots];
    size_t                                      splitStagedBytes[Slots] = {};
    std::atomic<uint64_t>   splitDecodeUs{0};
    std::atomic<uint32_t>   splitDecodes{0}, splitDecodesLate{0};
    std::atomic<bool>       splitPlanPending{false};    // the render thread asked for a plan: early decoding stops
    Staged* stageTexture(Texture* t, uint32_t slot);
    void predecode(render::Frame& frame);
    std::atomic<uint64_t>   splitResolveUs{0};
    std::atomic<bool>       splitWaiting{false};
    SplitStream             splitStream;
    gles::Api               splitGl;
    uint16_t                vpAttributes[render::VpCount] = {};               // inputs each vertex program declares
    GLuint                  splitSamplerObjects[1024] = {};
    // gles_static (with gles_split): a draw whose vertices and indices lie in buffers the layer wrote once reads them
    // from GL buffers uploaded once (again if the layer writes them), through one vertex array object per (vertex
    // buffer, index buffer, layout, inputs) with offsets from the buffer's start, and a base vertex for the draw's
    // place in it. Other draws keep client arrays in vertex array 0. Off by default.
    bool                    staticBuffers = false;
    bool                    batch2d = true;
    bool                    sortOpaque = true;
    bool                    fastBind = true;
    bool                    mergeStatic = true;
    static const size_t     SplitBatchCap = 2u << 20;
    std::vector<uint8_t>    splitBatchVerts;
    size_t                  splitBatchUsed = 0;
    std::vector<uint32_t>   splitOrder;
    struct SortItem
    {
        uint32_t    idx;
        uint32_t    ibOff;
        uint64_t    key1, key2;
        const void* vb;
        const void* ib;
    };
    std::vector<SortItem>   splitSortItems;
    struct VaoKey
    {
        GLuint      vb, ib;
        uint32_t    layoutInputs;
        bool operator==(const VaoKey& o) const { return vb == o.vb && ib == o.ib && layoutInputs == o.layoutInputs; }
    };
    struct VaoKeyHash
    {
        size_t operator()(const VaoKey& k) const
        {
            return size_t((uint64_t(k.vb) * 0x9E3779B97F4A7C15ull) ^ (uint64_t(k.ib) << 20) ^ k.layoutInputs);
        }
    };
    GLuint staticUpload(Buffer* b);
    GLuint vaoFor(Buffer* vb, Buffer* ib, uint8_t layoutId, uint32_t inputs);
    void sortSceneOpaque(const render::Frame& frame, const render::Scene& scene, bool depth,
                         std::vector<uint32_t>& order, std::vector<SortItem>& items,
                         const Slot::StaticRef* staticRefs);
    uint32_t mergeSceneBatch2d(const render::Frame& frame, const render::Scene& scene,
                               const std::vector<uint32_t>& order, uint32_t startIdx,
                               std::vector<uint8_t>& verts, size_t& used, render::DrawCall* mergedOut);
    struct SplitStats
    {
        uint32_t frames = 0, uploads = 0, staticDraws = 0, vaoBinds = 0, vaoCreates = 0;
        uint32_t drawElements = 0, drawArrays = 0, uniformCalls = 0, pixelCalls = 0;
        uint32_t texBinds = 0, samplerBinds = 0, fboBinds = 0, programBinds = 0;
        uint32_t batched2dRemoved = 0, sortedOpaqueRuns = 0;
        uint64_t staticBytes = 0;
        uint64_t planUs = 0, replayUs = 0, waitUs = 0, words = 0, uploadUs = 0;
    }                       splitStats;
    std::atomic<uint64_t>   splitPlanUs{0};
    static int splitEntry(void* self);
    void splitRun();
    void planScenes(render::Frame& frame);
    void planDraw(const render::Frame& frame, const render::DrawCall& d);
    bool planStatic(const render::Frame& frame, const render::DrawCall& d, const render::VertexLayout& layout, uint32_t attributes);
    void drawFrameSplit(render::Frame& frame);
    void replaySplit(render::Frame& frame);
    GLuint splitSampler(uint32_t key);

    // world_batch (stage 2 of docs/ROUTE_B_PLAN.md): opaque static world draws baked into world space once, in GL
    // buffers of up to 65535 vertices per vertex layout (chunks); per scene, the baked draws of one material and
    // chunk drawn as one with uWvp = the view-projection (DrawCall::world). A chunk fills in CPU memory and is
    // uploaded once into a new GL buffer when sealed (full, or 60 frames after it opened): writing into a buffer the
    // GPU reads stalls the Mali driver for milliseconds. Draws baked into an open chunk are drawn as before.
    bool                    worldBatch = false;
    uint64_t                bakeBudget = 64ull << 20;
    struct BakeKey
    {
        const void*     vertices;
        const uint16_t* indices;
        uint32_t        count, vertexCount;
        uint32_t        world[12];      // the world matrix's bits but its last column (0, 0, 0, 1)
        bool operator==(const BakeKey& o) const { return memcmp(this, &o, sizeof(*this)) == 0; }
    };
    static uint64_t hashWords(uint64_t h, const void* data, size_t bytes)
    {
        const uint8_t* p = static_cast<const uint8_t*>(data);
        for (; bytes >= 8; bytes -= 8, p += 8)
        {
            uint64_t w;
            memcpy(&w, p, 8);
            h = (h ^ w) * 0x9E3779B97F4A7C15ull;
            h ^= h >> 29;
        }
        for (; bytes; --bytes, ++p)
            h = (h ^ *p) * 0x100000001B3ull;
        return h;
    }
    struct BakeKeyHash
    {
        size_t operator()(const BakeKey& k) const
        {
            const uint64_t h = hashWords(0x84222325CBF29CE4ull, &k, sizeof(k));
            return size_t(h ^ (h >> 32));
        }
    };
    struct BakeEntry
    {
        uint32_t                chunk;
        const Buffer*           vertexBuffer;   // their writes are checked per use (static: written once)
        const Buffer*           indexBuffer;
        std::vector<uint16_t>   indices;        // rebased to the chunk
    };
    struct BakeChunk
    {
        GLuint                  buffer = 0;     // once sealed
        uint8_t                 layout = 0;
        uint32_t                stride = 0;
        uint32_t                used = 0;       // vertices
        uint32_t                opened = 0;     // frame of its first bake
        bool                    sealed = false;
        std::vector<uint8_t>    data;           // until sealed
    };
    std::unordered_map<BakeKey, BakeEntry, BakeKeyHash> bakeCache;
    std::vector<BakeChunk>  bakeChunks;
    std::vector<uint32_t>   bakeOpenChunk;  // per layout: the chunk filling, ~0u for none
    uint64_t                bakeBytes = 0;
    std::vector<uint16_t>   mergeIndices;
    std::vector<float>      mergeConstants;
    struct Candidate
    {
        uint64_t            key;
        uint32_t            n;
        const BakeEntry*    entry;
        bool operator<(const Candidate& o) const { return key != o.key ? key < o.key : n < o.n; }
    };
    std::vector<Candidate>  candidates;
    std::vector<int32_t>    groupOfDraw;    // per draw of the scene: -1 drawn alone, -2 drawn by its group, else the
                                            // group's first candidate
    std::vector<uint32_t>   groupEnd;       // per candidate starting a group: one past its last candidate
    // Vertex and index memory the game freed (Impl::destroy), for the bake cache: guarded by garbageLock.
    std::vector<std::pair<uintptr_t, uintptr_t>> freedRanges;
    // Overrides of draw() for a merged draw: its vertex constants, and its vertices in a GL buffer from offset 0.
    const float*            vertexOverride = nullptr;
    GLuint                  bakedBuffer = 0;
    struct WorldStats
    {
        uint32_t frames = 0, candidates = 0, baked = 0, pending = 0, bakes = 0, unbaked = 0, merged = 0;
        uint32_t glDraws = 0, indices = 0, invalidated = 0, resets = 0, seals = 0;
        uint64_t bakeUs = 0, mergeUs = 0, sealUs = 0;
        float    worstError = 0.0f;
    }                       worldStats;
    void drawSceneWorld(render::Frame& frame, const render::Scene& scene);
    const BakeEntry* bake(const render::Frame& frame, const render::DrawCall& d, bool allowNew);
    void resetBakes();
    void dropFreedBakes();
    void sealChunks(uint32_t frameIndex);
    void drawMerged(render::Frame& frame, const std::vector<uint32_t>& members, const render::Scene& scene);
    GLuint                  blitProgram = 0;
    GLint                   blitGamma = -1;
    GLuint                  overlayProgram = 0;     // a texture with its alpha, no gamma (the keyboard)
    GLuint                  imeTexture = 0;
    uint32_t                imeVersion = ~0u, imeWidth = 0, imeHeight = 0;
    std::vector<uint32_t>   imePixels;
    // Frame rate meter (toggleFps): shown, its texture and picture, and the game frames counted since the last
    // update (render thread).
    std::atomic<bool>       fpsOn{false};
    GLuint                  fpsTexture = 0;
    std::vector<uint32_t>   fpsPixels;
    uint32_t                fpsFrames = 0, fpsSince = 0;
    bool                    fpsDirty = true;
    // What the display shows, for repeats while the keyboard is up and the game presents nothing.
    GLuint                  lastTexture = 0;
    uint32_t                lastWidth = 0, lastHeight = 0;
    float                   lastU1 = 1.0f, lastV1 = 1.0f;
    std::vector<uint32_t>   scratch;            // decoded RGBA texels
    std::vector<uint16_t>   scratch16;
    // timing_log: where the render thread's time goes, summed over game frames and logged every StatsFrames.
    struct Stats
    {
        uint32_t    frames = 0, draws = 0;
        uint64_t    resolveUs = 0, drawFrameUs = 0, presentUs = 0, swapUs = 0;
        uint64_t    drawCallUs = 0;                     // inside glDrawElements / glDrawArrays
        uint64_t    setupUs = 0;                        // the rest of draw(): programs, constants, textures, state
        uint64_t    uploadUs = 0;                       // frame data, buffers and textures uploaded
        uint32_t    bufferUploads = 0, programs = 0, textureBinds = 0, samplerSets = 0, blockBinds = 0;
        uint32_t    uniformCalls = 0, uniformSkips = 0, pointerCalls = 0, pointerSkips = 0, mergedStaticDraws = 0;
        // Merge potential (timing_log): consecutive draws of a scene against the one before. "Joinable": same state,
        // viewport and constant values, triangle lists, so one GL draw could do both without a visible change;
        // either on the same vertices (indices concatenated) or on others (vertices copied, bytes counted).
        uint32_t    mergeSeen = 0, mergeSameVertices = 0, mergeCopy = 0, mergeStrips = 0;
        uint32_t    mergeVertexConstants = 0, mergeFragmentConstants = 0, mergeViewport = 0, mergeState = 0;
        uint64_t    mergeCopyBytes = 0;
        uint32_t    mergeRuns = 0;      // runs of two or more joinable draws (GL draws after merging = seen - joined)
        // Constant-array batching potential (timing_log): runs of consecutive triangle-list draws whose state,
        // viewport and fragment constants are equal (vertex constants may differ). Runs by length 2-3, 4-7, 8-15,
        // 16-31, 32+; per vertex program the draws in runs, their pairs, and which constant fields differ.
        uint32_t    batchRuns[5] = {}, batchDraws = 0, batchIndices = 0;
        uint64_t    batchVertexBytes = 0;
        uint32_t    batchProgramDraws[render::VpCount] = {}, batchProgramPairs[render::VpCount] = {};
        uint32_t    batchFieldDiffs[render::VpCount][16] = {};
        // Draws per vertex program by where their vertices are: the frame's arena (user-pointer draws), a buffer
        // written once (static), a buffer written more than once; and their triangles.
        uint32_t    sourceDraws[render::VpCount][3] = {};
        uint64_t    sourceTriangles[render::VpCount] = {};
        // Static world draws (world programs, static vertices) per scene by material: distinct (state, viewport,
        // fragment constants) keys, opaque and blended apart. Opaque keys = GL draws if each material were one draw.
        uint32_t    worldStatic = 0, worldOpaqueKeys = 0, worldBlended = 0, worldBlendedKeys = 0;
        // The same with each texture as its size and format (texture arrays), and the array classes used.
        uint32_t    worldOpaqueClassKeys = 0;
        std::map<uint64_t, uint32_t> textureClasses;    // (format, levels, width, height) -> textures seen (frames)
        // Draws by pass: the target's kind and size (back buffer, cube face, 2D target), summed over the frames.
        std::map<std::string, uint32_t> passDraws;
        std::map<std::string, uint64_t> passUs;
        uint64_t    gpuProbeUs = 0;
        uint32_t    gpuProbeCount = 0, gpuProbeMaxUs = 0;
        uint64_t    acquireUs = 0, waitAuxUs = 0;
        uint32_t    acquireMaxUs = 0;
        uint64_t    bufferBytes = 0, arenaBytes = 0, constantBytes = 0;
    };
    bool                    statsOn = false;
    bool                    gpuProbe = false;
    // hitch_log: the render thread's one-off GL work of the current frame (texture and buffer uploads, garbage),
    // its waits for the split plan and its program creations, as render parts (perf.h) of the present.
    bool                    hitchOn = false;
    uint64_t                hitchUploadUs = 0, hitchWaitUs = 0, hitchProgramUs = 0;
    // timing_log: programs created (compiled and linked) since the last stats line.
    uint32_t                createdPrograms = 0;
    uint64_t                createdProgramUs = 0, createdProgramMaxUs = 0;
    // Program list (usePrograms: gles_programs.bin beside the log). The key of every program linked, with the driver's
    // binary of it. At start-up the render thread links the listed programs, from the binaries when the driver takes
    // them back, so a race compiles none it has met before; programs met later are added, and a writer thread
    // rewrites the file.
    struct ProgramEntry
    {
        uint32_t                key = 0;
        uint32_t                format = 0;
        std::vector<uint8_t>    binary;
    };
    std::string             programListPath;        // render thread, from programListRequest
    std::string             programListRequest;     // usePrograms (under lock)
    std::string             programListStamp;       // the build, driver and settings the binaries belong to
    std::mutex              programEntriesMutex;
    std::map<uint32_t, std::shared_ptr<const ProgramEntry>> programEntries;    // programEntriesMutex
    bool                    programBinaries = false;    // the driver hands binaries out and takes them back
    bool                    programListDirty = false;
    uint64_t                programListSavedUs = 0;
    uint32_t                programsFromBinary = 0;
    std::atomic<bool>       programWarmPending{false};
    std::mutex              programWriteMutex;          // one writer at a time
    void loadProgramList();
    void warmPrograms();
    void keepProgram(uint32_t key, GLuint id);
    void saveProgramList(bool wait);

    // Work moved off the frames (docs/PERF_60FPS_PLAN.md, "1% lows"). Each one runs in the render thread's idle time
    // (no frame to draw) and in the slack after a frame's swap: the frame period less the longest recent frame's work
    // and a margin, so the next frame still makes its vblank.
    //
    // gles_early: a texture's GL object (decoded and uploaded) and, with gles_static, a static buffer's, made before
    // their first draw. The game thread queues each texture at its first write and each buffer when made; the render
    // thread takes one once its writes have stopped (EarlyTextureQuietMs, EarlyBufferQuietMs). destroy() takes an object
    // out of the queue, and waits while the render thread works on it (earlyBusy). Paused while the system has less
    // than gles_early_min_free_mb available.
    bool                    early = false;
    std::mutex              earlyMutex;
    std::condition_variable earlyIdle;                  // earlyBusy cleared
    struct EarlyItem
    {
        void*   object;
        bool    buffer;
    };
    std::deque<EarlyItem>   earlyQueue;                 // earlyMutex
    const void*             earlyBusy = nullptr;        // earlyMutex
    std::atomic<uint32_t>   earlyCount{0};
    uint32_t                earlyMinFreeMb = 160;
    uint64_t                earlyMemCheckUs = 0;
    bool                    earlyMemLow = false;
    double                  earlyUsPerByte = 0.012;     // upload cost estimate, learnt
    // gles_spread_deletes: released GL objects wait in a backlog, a few deleted at each frame's start (within
    // DeleteFrameUs) and the rest in the idle time and slack, instead of all at the start of the frame after their
    // release.
    bool                    spreadDeletes = false;
    struct Garbage
    {
        std::vector<GLuint> textures, renderbuffers, buffers;
        size_t size() const { return textures.size() + renderbuffers.size() + buffers.size(); }
    };
    Garbage                 backlog;                    // render thread
    // Slack: the render thread's work of the last frames (from taking the frame to its swap) and the display refresh.
    uint32_t                recentWorkUs[16] = {};
    uint32_t                recentWorkAt = 0;
    uint32_t                refreshUs = 16667;
    struct EarlyStats
    {
        uint32_t textures = 0, buffers = 0, deletes = 0, idleRounds = 0, slackRounds = 0;
        uint64_t bytes = 0, uploadUs = 0, deleteUs = 0, slackUs = 0;
        uint32_t maxUs = 0;
    }                       earlyStats;
    bool earlyStep(uint64_t untilUs, bool any);     // one ready object that fits before untilUs (any: the first ready)
    uint32_t earlyWork(uint64_t untilUs, bool idle);    // objects made
    uint32_t deleteBacklog(uint64_t untilUs, bool all);     // objects deleted
    void slackWork(uint32_t workUs, uint32_t vblanks);
    void earlyForget(void* object, bool* queued);           // game thread (destroy)
    void earlyQueueTexture(Texture* t);                     // game thread

    // gles_present_queue: one more image of buffering. The render thread composes each image (the frame, the meter and
    // the keyboard) into one of PresentImages display textures and queues it; a presenter thread with its own context
    // on the window draws the queued images in order and swaps. So a frame that takes up to about two frame periods
    // still makes its vblank when the one before was quick, for one more frame of latency. The render thread's context
    // moves to a pbuffer (or none); framePresented gets each image's display time from the presenter.
    static const uint32_t   MaxPresentImages = 12;
    uint32_t                presentImageCount = 2;     // gles_present_images (2..MaxPresentImages)
    bool                    presentQueue = false;      // on once the presenter runs
    bool                    presentQueueWanted = false; // gles_present_queue
    bool                    presentPace = false;       // gles_present_pace
    bool                    directPace = false;        // gles_direct_pace
    bool                    paceAdaptive = true;       // gles_pace_adaptive
    uint32_t                paceUs = 31500;            // gles_pace_us
    std::atomic<uint32_t>   targetFps{30};             // frame_rate (30, 60, 90, 120)
    uint64_t                lastDirectSwapUs = 0;
    int                     swapIntervalMode = -1;     // gles_swap_interval (-1 auto, 0/1/2 explicit)
    SDL_GLContext           presenterContext = nullptr;
    Thread*                 presenterThread = nullptr;
    void*                   renderSurface = nullptr;    // the render context's pbuffer (EGLSurface), or null
    std::mutex              queueMutex;
    std::condition_variable queueReady;                 // presenter: an image queued, or stop
    std::condition_variable queueFree;                  // render thread: an image free
    struct DisplayImage
    {
        GLuint      texture = 0, fbo = 0;
        GLsync      shown = nullptr;    // after the presenter's draw of it (presenter context), until the image is reused
    };
    DisplayImage            displayImages[MaxPresentImages];
    struct Queued
    {
        uint32_t    image, vblanks, frame;
        GLsync      fence;              // after the render thread's draws of the image
    };
    std::deque<Queued>      displayQueue;               // queueMutex
    std::vector<uint32_t>   displayFree;                // queueMutex
    struct Displayed
    {
        uint32_t    frame, at;
    };
    std::vector<Displayed>  displayed;                  // queueMutex: images shown, for framePresented
    bool                    presenterStop = false;      // queueMutex
    int                     presenterStarted = 0;       // queueMutex: 1 running, -1 failed
    int                     composing = -1;             // render thread: the image being composed
    GLuint                  windowFbo = 0;              // render thread: where present() and the overlays draw
    uint32_t                acquireWaitUs = 0;          // render thread: this frame's wait in acquireImage
    std::atomic<uint64_t>   presenterWaitUs{0};
    std::atomic<uint32_t>   presenterWaitMaxUs{0};
    struct FrameMeta
    {
        uint32_t    frame = 0, renderUs = 0, calls = 0, triangles = 0;
    };
    FrameMeta               frameMeta[16];              // render thread: the last frames queued, by frame % 16
    uint32_t acquireImage();                            // render thread: wait time in us
    void queueImage(uint32_t vblanks, uint32_t frame);
    void reportDisplayed();
    bool startPresenter();
    void stopPresenter();
    static int presenterEntry(void* self);
    void presenterRun();

    // GL state as last set (render thread).
    struct State
    {
        GLuint      program = ~0u;
        GLuint      framebuffer = ~0u;
        int         blend = -1;
        GLenum      src = 0, dst = 0, srcAlpha = 0, dstAlpha = 0;
        int         colorMask = -1;
        int         depthTest = -1, depthMask = -1;
        GLenum      depthFunc = 0;
        int         cull = -1;
        GLenum      frontFace = 0;
        GLint       viewport[4] = { -1, -1, -1, -1 };
        float       depthRange[2] = { -1.0f, -1.0f };
        GLuint      textures[render::MaxSamplers] = {};
        GLenum      targets[render::MaxSamplers] = {};
        uint32_t    activeUnit = ~0u;
        uint32_t    arrays = 0;             // enabled vertex attribute arrays
    };
    bool                    cullSwap = false;

    // What a GL context has: its state cache, its own programs (uniform values are program state), its framebuffer
    // objects (not shared between contexts), its vertex input and sampler caches, statistics. The main context
    // draws and presents; with gles_pipeline a second one (aux) draws the reflection scenes on another core.
    struct Ctx
    {
        State                                   state;
        std::unordered_map<uint32_t, Program>   programs;           // vertex | fragment << 8 | variant << 16
        std::unordered_map<uint32_t, GLuint>    fragmentShaders;    // fragment program | variant << 8
        std::vector<Framebuffer>                framebuffers;
        Input                                   inputs[16];
        uint32_t                                genericSet = 0;
        GLuint                                  boundArray = ~0u, boundElement = ~0u;
        uint32_t                                drawIndex = 0;      // frame being drawn
        Stats                                   stats;
        GLuint                                  samplerObjects[1024] = {};     // gles_pipeline: by samplerKey
        GLuint                                  samplers[render::MaxSamplers] = { ~0u, ~0u, ~0u, ~0u };
        GLuint                                  copyFramebuffers[2] = {};
        uint32_t                                lastProgramKey = ~0u;
        Program*                                lastProgram = nullptr;
        uint64_t                                lastRasterBits = ~0ull;
        uint16_t                                lastDrawViewport = 0xffff;
        const Texture*                          lastBoundTex[render::MaxSamplers] = {};
        uint32_t                                lastBoundSam[render::MaxSamplers] = { ~0u, ~0u, ~0u, ~0u };
        std::unordered_map<VaoKey, GLuint, VaoKeyHash> vaos;
        uint32_t                                vaoGeneration = 1;
        GLuint                                  boundVao = 0;
        std::vector<uint32_t>                   sceneOrder;
        std::vector<SortItem>                   sortItems;
        std::vector<uint8_t>                    batchVerts;
        // gles_split planner: the texture and sampler key it last bound per unit, and its program.
        const Texture*                          splitTextures[render::MaxSamplers] = {};
        uint32_t                                splitSamplers[render::MaxSamplers] = {};
        Program*                                splitProgram = nullptr;
    };
    Ctx                     mainCtx, auxCtx;
    static thread_local Ctx* current;
    static Ctx& cx() { return *current; }
    void forgetState(Ctx& c);

    // gles_pipeline (render threads; set by init, resolved by initGl).
    bool                    pipeline = false;
    bool                    pipeSkipCopy = true;
    bool                    pipePreResolve = true;
    bool                    pipeBalance = true;
    bool                    pipeDeferWait = true;
    bool                    fastDraw = true;
    bool                    flushFbo = false;
    bool                    pipeDropHeavy = false;
    int                     pipeBalChoice = 0;          // 0 unset, 1 aux draws B [mid..origSplit), 2 aux draws A [origLead..mid)
    uint32_t                pipeOverCount = 0, pipeUnderCount = 0;
    GLsync                  pendingAuxFence = nullptr;
    uint32_t                pendingAuxFrame = 0;
    uint32_t                auxUploads = 0;
    Thread*                 auxThread = nullptr;
    Thread*                 pipeResolveThread = nullptr;
    Mutex                   pipeResolveMutex{"gles_preresolve", false};
    CondVar                 pipeResolveWake{"gles_preresolve_wake", pipeResolveMutex};
    CondVar                 pipeResolveDone{"gles_preresolve_done", pipeResolveMutex};
    std::deque<render::Frame*> pipeResolveQueue;
    bool                    pipeResolveStop = false;
    CondVar                 auxWake{"gles_aux", lock};      // second context: a frame or stop
    CondVar                 mainDone{"gles_main_done", lock};   // the main context finished a frame (lock)
    struct Handoff
    {
        render::Frame*      frame;
        uint32_t            lead, split;    // scenes [lead, split) drawn by the second context
        GLsync              uploadFence;    // after prepareFrame / makeVersioned uploads on the second context
        GLsync              fence;          // after them
        std::vector<GLuint> textures, renderbuffers, buffers;   // garbage the main context deletes
    };
    Handoff                 handoff[Slots];
    uint32_t                handoffFirst = 0, handoffCount = 0;
    uint32_t                mainFinished = 0;                   // frames the main context has drawn (lock)
    GLsync                  mainFences[Slots] = {};             // after the main context's draws of a frame
    // Second context only.
    std::vector<const void*> prevMainWritten, prevMainDepths;  // targets and depths of the main context's scenes
    uint32_t                waitMainFor = 0;                    // the next frame's reflections wait for this one
    // NFSU_GLES_LOCK (test): the two contexts' GL calls never at the same time. Mesa 22's llvmpipe scans the other
    // contexts' scenes unlocked when a resource is mapped (every client-array draw), and crashes with two drawing.
    bool                    glTestLock = false;
    std::mutex              glTestMutex;
    void*                   eglDisplay = nullptr;
    void*                   eglAux = nullptr;
    void*                   eglAuxSurface = nullptr;
    struct
    {
        uint32_t frames = 0, pipelined = 0, balanced = 0, draws = 0, scenes = 0, fallbacks = 0;
        uint64_t us = 0, resolveUs = 0, prepUs = 0, planUs = 0, waitMainUs = 0, copyTexUs = 0, drawScenesUs = 0;
        uint64_t flushUs = 0;
    }                       auxStats;
    bool initGl();
    void shutdownGl();
    static int threadEntry(void* self);
    void run();

    // Render thread.
    GLuint compile(GLenum kind, const std::string& source, const char* name);
    Program* program(uint8_t vertexProgram, uint8_t fragmentProgram, uint32_t variant);
    void prepareTexture(Texture* t);
    void uploadTexture(Texture* t);
    void uploadLevels(Texture* t, uint32_t writes, GLenum format, GLenum type, const uint8_t* data,
                      const uint32_t offsets[6 * 16]);
    GLuint renderbuffer(Depth* d);
    GLuint framebuffer(Texture* color, GLuint name, uint32_t face, Depth* depth, uint32_t width, uint32_t height);
    void collectGarbage(bool all = false);
    void drawFrame(render::Frame& frame);
    void draw(const render::Frame& frame, const render::DrawCall& d, const Slot::StaticRef* staticRef = nullptr);
    void present(GLuint texture, uint32_t width, uint32_t height, float u1, float v1);
    void presentLayer(const Present& image);
    void drawKeyboard();
    void drawFps(bool gameFrame);
    void screenshot();
    void swap(uint32_t vblanks, bool gameFrame = false, uint32_t frame = 0);
    GLuint link(const char* vertex, const char* fragment, const char* name);

    void bindFramebuffer(GLuint id);
    void setViewport(GLint x, GLint y, GLint w, GLint h);
    void setBlend(bool on, GLenum src, GLenum dst, GLenum srcAlpha, GLenum dstAlpha);
    void setColorMask(int mask);
    void setDepth(bool test, bool write, GLenum func);
    void setCull(uint8_t mode);
    void useProgram(GLuint id);
    void bindTexture(uint32_t unit, GLenum target, GLuint name, bool needActive = false);
    void bindVao(GLuint name);
    void bindArray(GLuint name);
    void bindElement(GLuint name);
    // The GL buffer holding pointer (the frame's arena or a game buffer, uploaded if stale) and the pointer's offset
    // in it; 0 when it is neither (client memory).
    GLuint bufferOf(const void* pointer, uintptr_t* offset);
    uint32_t stageConstants(const render::Frame& frame, uint32_t offset, uint32_t floats);
    void uploadFrameData(const render::Frame& frame, uint32_t slot);
    void setArrays(uint32_t mask);

    // Versioned targets (gles_pipeline): the GL texture a frame samples (the newest version written up to it) and
    // the one it writes (its parity's version, first brought up to date from the other).
    GLuint sampleName(const Texture* t, uint32_t frame) const;
    GLuint writeName(Texture* t, uint32_t frame, uint8_t skipCopyMask = 0);
    void copyTexture(const Texture* t, GLuint from, GLuint to, uint8_t faceMask = 0x3f);
    void makeVersioned(Texture* t, uint32_t frame);
    GLuint samplerObject(const Texture* t, const render::Sampler& sm, bool cube);
    void bindSampler(uint32_t unit, GLuint sampler);
    Garbage takeGarbage();
    void purgeGarbage(const Garbage& g);         // this context's framebuffers and caches
    void deleteGarbage(const Garbage& g);
    void countMerges(const render::Frame& frame, const render::Scene& scene);
    void drawScenes(render::Frame& frame, uint32_t first, uint32_t end);
    void resolveStaticRefs(render::Frame& frame);
    static int pipeResolveEntry(void* self);
    void pipeResolveRun();
    void prepareFrame(render::Frame& frame);    // every texture and depth of the frame (uploads)
    uint32_t planSplit(const render::Frame& frame, uint32_t* lead, bool* mainWritesVersioned, bool* newVersions);
    bool initAux();
    void shutdownAux();
    static int auxEntry(void* self);
    void auxRun();
    void waitMain(uint32_t frame, std::unique_lock<std::mutex>& gate);
    void waitFence(GLsync fence, const char* what, uint32_t frame);
    void consumeAuxFence();
    void logStats();

    // Game thread.
    void destroy(const Pending& p);
    void freeReleases();
};

thread_local Device::Impl::Ctx* Device::Impl::current = nullptr;

// ---- Render thread: initialisation ---------------------------------------------------------------------------------

GLuint Device::Impl::compile(GLenum kind, const std::string& source, const char* name)
{
    const GLuint shader = gl.CreateShader(kind);
    const char* text = source.c_str();
    gl.ShaderSource(shader, 1, &text, nullptr);
    gl.CompileShader(shader);
    GLint ok = 0;
    gl.GetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok)
    {
        char log[2048] = {};
        gl.GetShaderInfoLog(shader, sizeof(log) - 1, nullptr, log);
        logError("gles: %s shader %s does not compile: %s", kind == GL_VERTEX_SHADER ? "vertex" : "fragment", name,
                 log);
        gl.DeleteShader(shader);
        return 0;
    }
    return shader;
}

static const char* const BlitVertex = R"(
attribute vec2 aPosition;
attribute vec2 aTexCoord;
varying highp vec2 vTexCoord;
void main()
{
    gl_Position = vec4(aPosition, 0.0, 1.0);
    vTexCoord = aTexCoord;
}
)";

static const char* const BlitFragment = R"(
precision mediump float;
varying highp vec2 vTexCoord;
uniform sampler2D uTexture;
uniform float uInvGamma;
void main()
{
    gl_FragColor = vec4(pow(texture2D(uTexture, vTexCoord).rgb, vec3(uInvGamma)), 1.0);
}
)";

static const char* const OverlayFragment = R"(
precision mediump float;
varying highp vec2 vTexCoord;
uniform sampler2D uTexture;
void main()
{
    gl_FragColor = texture2D(uTexture, vTexCoord);
}
)";

// A program of the present quad's inputs (aPosition 0, aTexCoord 1) with uTexture on unit 0; 0 on failure.
GLuint Device::Impl::link(const char* vertex, const char* fragment, const char* name)
{
    const GLuint v = compile(GL_VERTEX_SHADER, vertex, name);
    const GLuint f = compile(GL_FRAGMENT_SHADER, fragment, name);
    if (!v || !f)
        return 0;
    const GLuint id = gl.CreateProgram();
    gl.AttachShader(id, v);
    gl.AttachShader(id, f);
    gl.BindAttribLocation(id, 0, "aPosition");
    gl.BindAttribLocation(id, 1, "aTexCoord");
    gl.LinkProgram(id);
    gl.DeleteShader(v);
    gl.DeleteShader(f);
    GLint linked = 0;
    gl.GetProgramiv(id, GL_LINK_STATUS, &linked);
    if (!linked)
    {
        logError("gles: the %s program does not link", name);
        gl.DeleteProgram(id);
        return 0;
    }
    gl.UseProgram(id);
    gl.Uniform1i(gl.GetUniformLocation(id, "uTexture"), 0);
    gl.UseProgram(0);
    return id;
}

bool Device::Impl::initGl()
{
    context = SDL_GL_CreateContext(window);
    if (!context)
    {
        logError("gles: SDL_GL_CreateContext: %s", SDL_GetError());
        return false;
    }
    SDL_GL_MakeCurrent(window, context);
    if (!gl.load())
        return false;
    const char* version = reinterpret_cast<const char*>(gl.GetString(GL_VERSION));
    const char* renderer = reinterpret_cast<const char*>(gl.GetString(GL_RENDERER));
    const char* extensions = reinterpret_cast<const char*>(gl.GetString(GL_EXTENSIONS));
    es3 = version && strstr(version, "OpenGL ES 3") != nullptr;
    depth24 = es3 || (extensions && strstr(extensions, "GL_OES_depth24"));
    GLint attributes = 0, vertexUniforms = 0;
    gl.GetIntegerv(GL_MAX_VERTEX_ATTRIBS, &attributes);
    gl.GetIntegerv(GL_MAX_VERTEX_UNIFORM_VECTORS, &vertexUniforms);
    logInfo("gles: %s, %s; %d vertex attributes, %d vertex uniform vectors, %s depth, framebuffer discard %s",
            version ? version : "?", renderer ? renderer : "?", attributes, vertexUniforms, depth24 ? "24-bit" : "16-bit",
            gl.DiscardFramebufferEXT ? "on" : "off");
    if (attributes < int(render::UsageCount))
    {
        logError("gles: %d vertex attributes, %d needed", attributes, int(render::UsageCount));
        return false;
    }

    // Present and keyboard programs.
    blitProgram = link(BlitVertex, BlitFragment, "blit");
    overlayProgram = link(BlitVertex, OverlayFragment, "overlay");
    if (!blitProgram || !overlayProgram)
        return false;
    blitGamma = gl.GetUniformLocation(blitProgram, "uInvGamma");

    if (pipeline)
    {
        // A second context on another core draws the reflection scenes (drawScenes, auxRun).
        pipeline = es3 && gl.FenceSync && gl.ClientWaitSync && gl.DeleteSync && gl.BlitFramebuffer && gl.GenSamplers
                && gl.BindSampler && gl.SamplerParameteri && initAux();
        logInfo("gles: reflections %s (gles_pipeline)", pipeline ? "drawn by a second context on another core"
                                                                   : "drawn by the main context: no second context");
        vbo = ubo = vbo && !pipeline;
    }
    {
        GLint vectors = 0;
        gl.GetIntegerv(0x8DFB, &vectors);   // GL_MAX_VERTEX_UNIFORM_VECTORS
        logInfo("gles: %d vertex uniform vectors", int(vectors));
    }
    ubo = ubo && es3 && gl.BindBufferRange && gl.GetUniformBlockIndex && gl.UniformBlockBinding;
    if (ubo)
    {
        gl.GetIntegerv(UniformBufferAlignment, &uboAlign);
        uboAlign = uboAlign > 0 ? uboAlign : 16;
        gl.GenBuffers(Slots, constantBuffers);
    }
    if (vbo)
        gl.GenBuffers(Slots, arenaBuffers);
    logInfo("gles: vertex data in %s (gles_vbo), constants in %s (gles_ubo%s)", vbo ? "GL buffers" : "client memory",
            ubo ? "uniform buffers" : "uniforms", ubo ? "" : es3 ? "=off" : ": needs ES 3");
    if (ubo)
        logInfo("gles: uniform buffer offset alignment %d bytes", uboAlign);
    // Program binaries for the program list: kept for this build, driver and constant layout only.
    {
        GLint formats = 0;
        if (es3 && gl.GetProgramBinary && gl.ProgramBinary && gl.ProgramParameteri)
            gl.GetIntegerv(NumProgramBinaryFormats, &formats);
        programBinaries = formats > 0;
        programListStamp = std::string("build " __DATE__ " " __TIME__ "; ") + (version ? version : "?") + "; "
                         + (renderer ? renderer : "?") + (ubo ? "; uniform buffers" : "; uniforms");
    }

    // Vertex programs now: they are few, and a broken one shows in the log at once.
    for (int p = 0; p < render::VpCount; ++p)
    {
        const render::VertexProgram vp = render::VertexProgram(p);
        vertexShaders[p] = compile(GL_VERTEX_SHADER, gles::vertexSource(vp, ubo), render::vertexProgram(vp).name);
        if (worldBatchTest && !ubo)
        {
            const std::string clip = gles::clipVertexSource(vp);
            if (!clip.empty())
                clipShaders[p] = compile(GL_VERTEX_SHADER, clip, render::vertexProgram(vp).name);
        }
    }
    // gles_split: the inputs each vertex program declares, for the planner (it never links).
    for (int vp = 0; vp < render::VpCount; ++vp)
    {
        const std::string source = gles::vertexSource(render::VertexProgram(vp), false);
        for (uint32_t u = 0; u < render::UsageCount; ++u)
        {
            const std::string declaration = std::string(" ") + render::inputName(render::Usage(u)) + ";";
            for (size_t at = source.find(declaration); at != std::string::npos; at = source.find(declaration, at + 1))
            {
                const size_t line = source.rfind('\n', at);
                if (source.compare(line == std::string::npos ? 0 : line + 1, 9, "attribute") == 0)
                    vpAttributes[vp] |= uint16_t(1u << u);
            }
        }
    }
    if (split)
    {
        split = es3 && gl.GenSamplers && gl.BindSampler && gl.SamplerParameteri;
        if (split)
        {
            splitGl = splitApi();
            logInfo("gles: gles_split on: a helper core plans the draw path's GL calls, the render thread replays them");
        }
        else
        {
            logInfo("gles: gles_split needs ES 3 sampler objects: off");
        }
    }
    if (staticBuffers)
    {
        staticBuffers = (split || pipeline) && gl.GenVertexArrays && gl.BindVertexArray && gl.DeleteVertexArrays
                     && gl.DrawElementsBaseVertex;
        logInfo("gles: gles_static %s", staticBuffers ? "on: static geometry from GL buffers through vertex arrays"
                                                      : "needs gles_split or gles_pipeline, ES 3 vertex arrays and base vertex draws: off");
    }
    if (worldBatchTest)
        logInfo("gles: world_batch_test on: a scene's opaque static world draws of one material drawn as one "
                "(measurement; vertices transformed on the CPU every frame)");

    // Samplers without a texture read black.
    gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
    static const uint8_t blackTexel[4] = { 0, 0, 0, 255 };
    gl.GenTextures(1, &blackCube);
    gl.BindTexture(GL_TEXTURE_CUBE_MAP, blackCube);
    for (GLenum face = 0; face < 6; ++face)
        gl.TexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, blackTexel);
    gl.TexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.BindTexture(GL_TEXTURE_CUBE_MAP, 0);

    gl.GenTextures(1, &layerTexture);
    gl.BindTexture(GL_TEXTURE_2D, layerTexture);
    gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGB, WindowStride, MaxWindowHeight, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, nullptr);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl.BindTexture(GL_TEXTURE_2D, 0);

    gl.Disable(GL_DITHER);
    gl.Disable(GL_SCISSOR_TEST);
    gl.Disable(GL_STENCIL_TEST);
    swap(1);
    return true;
}

void Device::Impl::shutdownGl()
{
    if (!context)
        return;
    saveProgramList(true);
    {
        // A writer thread still writing finishes first.
        std::lock_guard<std::mutex> guard(programWriteMutex);
    }
    for (auto& p : cx().programs)
        if (p.second.id)
            gl.DeleteProgram(p.second.id);
    for (GLuint s : vertexShaders)
        if (s)
            gl.DeleteShader(s);
    for (auto& s : cx().fragmentShaders)
        if (s.second)
            gl.DeleteShader(s.second);
    for (Framebuffer& f : cx().framebuffers)
    {
        gl.DeleteFramebuffers(1, &f.id);
        if (f.ownDepth)
            gl.DeleteRenderbuffers(1, &f.ownDepth);
    }
    for (const auto& v : cx().vaos)
        gl.DeleteVertexArrays(1, &v.second);
    cx().vaos.clear();
    for (GLuint& sm : cx().samplerObjects)
        if (sm)
        {
            gl.DeleteSamplers(1, &sm);
            sm = 0;
        }
    cx().lastProgram = nullptr;
    cx().lastProgramKey = ~0u;
    if (blitProgram)
        gl.DeleteProgram(blitProgram);
    if (overlayProgram)
        gl.DeleteProgram(overlayProgram);
    SDL_GL_MakeCurrent(window, nullptr);
    SDL_GL_DeleteContext(context);
    context = nullptr;
}

// ---- Render thread: GL state ---------------------------------------------------------------------------------------

void Device::Impl::bindFramebuffer(GLuint id)
{
    if (cx().state.framebuffer != id)
    {
        gl.BindFramebuffer(GL_FRAMEBUFFER, id);
        cx().state.framebuffer = id;
    }
}

void Device::Impl::setViewport(GLint x, GLint y, GLint w, GLint h)
{
    if (cx().state.viewport[0] != x || cx().state.viewport[1] != y || cx().state.viewport[2] != w || cx().state.viewport[3] != h)
    {
        gl.Viewport(x, y, w, h);
        cx().state.viewport[0] = x;
        cx().state.viewport[1] = y;
        cx().state.viewport[2] = w;
        cx().state.viewport[3] = h;
    }
}

void Device::Impl::setBlend(bool on, GLenum src, GLenum dst, GLenum srcAlpha, GLenum dstAlpha)
{
    if (cx().state.blend != int(on))
    {
        if (on)
            gl.Enable(GL_BLEND);
        else
            gl.Disable(GL_BLEND);
        cx().state.blend = on;
    }
    if (on && (cx().state.src != src || cx().state.dst != dst || cx().state.srcAlpha != srcAlpha || cx().state.dstAlpha != dstAlpha))
    {
        gl.BlendFuncSeparate(src, dst, srcAlpha, dstAlpha);
        cx().state.src = src;
        cx().state.dst = dst;
        cx().state.srcAlpha = srcAlpha;
        cx().state.dstAlpha = dstAlpha;
    }
}

void Device::Impl::setColorMask(int mask)
{
    if (cx().state.colorMask != mask)
    {
        gl.ColorMask((mask & 1) != 0, (mask & 2) != 0, (mask & 4) != 0, (mask & 8) != 0);
        cx().state.colorMask = mask;
    }
}

void Device::Impl::setDepth(bool test, bool write, GLenum func)
{
    if (cx().state.depthTest != int(test))
    {
        if (test)
            gl.Enable(GL_DEPTH_TEST);
        else
            gl.Disable(GL_DEPTH_TEST);
        cx().state.depthTest = test;
    }
    if (cx().state.depthMask != int(write))
    {
        gl.DepthMask(write ? GL_TRUE : GL_FALSE);
        cx().state.depthMask = write;
    }
    if (test && cx().state.depthFunc != func)
    {
        gl.DepthFunc(func);
        cx().state.depthFunc = func;
    }
}

// Direct3D culls clockwise (2) or counter-clockwise (3) triangles; with y negated GL sees the other winding.
void Device::Impl::setCull(uint8_t mode)
{
    const bool on = mode == 2 || mode == 3;
    if (cx().state.cull != int(on))
    {
        if (on)
            gl.Enable(GL_CULL_FACE);
        else
            gl.Disable(GL_CULL_FACE);
        cx().state.cull = on;
    }
    if (!on)
        return;
    // Back faces (GL_BACK, the default) are culled: front is the winding that stays.
    const bool cullClockwise = (mode == 2) != cullSwap;
    const GLenum front = cullClockwise ? GL_CW : GL_CCW;
    if (cx().state.frontFace != front)
    {
        gl.FrontFace(front);
        cx().state.frontFace = front;
    }
}

void Device::Impl::useProgram(GLuint id)
{
    if (cx().state.program != id)
    {
        ++cx().stats.programs;
        gl.UseProgram(id);
        cx().state.program = id;
    }
}

// Binds a texture to a unit and leaves that unit active, so texture calls that follow act on it.
void Device::Impl::bindTexture(uint32_t unit, GLenum target, GLuint name, bool needActive)
{
    if (fastBind && !needActive && cx().state.textures[unit] == name && cx().state.targets[unit] == target)
        return;
    if (cx().state.activeUnit != unit)
    {
        gl.ActiveTexture(GL_TEXTURE0 + unit);
        cx().state.activeUnit = unit;
    }
    if (cx().state.textures[unit] == name && cx().state.targets[unit] == target)
        return;
    ++cx().stats.textureBinds;
    gl.BindTexture(target, name);
    cx().state.textures[unit] = name;
    cx().state.targets[unit] = target;
    cx().lastBoundTex[unit] = nullptr;
}

void Device::Impl::bindVao(GLuint name)
{
    if (cx().boundVao != name)
    {
        gl.BindVertexArray(name);
        cx().boundVao = name;
    }
}

void Device::Impl::bindArray(GLuint name)
{
    if (cx().boundArray != name)
    {
        gl.BindBuffer(GL_ARRAY_BUFFER, name);
        cx().boundArray = name;
    }
}

void Device::Impl::bindElement(GLuint name)
{
    if (cx().boundElement != name)
    {
        gl.BindBuffer(GL_ELEMENT_ARRAY_BUFFER, name);
        cx().boundElement = name;
    }
}

GLuint Device::Impl::bufferOf(const void* pointer, uintptr_t* offset)
{
    const uintptr_t at = uintptr_t(pointer);
    if (arenaBytes && at >= uintptr_t(arenaBase) && at < uintptr_t(arenaBase) + arenaBytes)
    {
        *offset = at - uintptr_t(arenaBase);
        return arenaName;
    }
    Buffer* b = lastBuffer;
    if (!b || at < uintptr_t(b->data) || at >= uintptr_t(b->data) + b->size)
    {
        b = nullptr;
        LwLockGuard guard(buffersLock);
        auto it = buffers.upper_bound(at);
        if (it != buffers.begin())
        {
            --it;
            if (at < it->first + it->second->size)
                b = it->second;
        }
    }
    if (!b)
        return 0;
    lastBuffer = b;
    // Writes of the layer (Unlock) count up: the whole buffer again when they changed.
    const uint32_t writes = b->writes.load(std::memory_order_acquire);
    if (!b->name || b->uploaded != writes)
    {
        const bool fresh = !b->name;
        if (fresh)
            gl.GenBuffers(1, &b->name);
        const uint64_t start = statsOn ? ticksUs() : 0;
        ++cx().stats.bufferUploads;
        cx().stats.bufferBytes += b->size;
        bindArray(b->name);
        if (fresh)
            gl.BufferData(GL_ARRAY_BUFFER, GLsizeiptr(b->size), b->data, GL_DYNAMIC_DRAW);
        else
            gl.BufferSubData(GL_ARRAY_BUFFER, 0, GLsizeiptr(b->size), b->data);
        b->uploaded = writes;
        if (statsOn)
            cx().stats.uploadUs += ticksUs() - start;
    }
    *offset = at - uintptr_t(b->data);
    return b->name;
}

// The byte offset in the frame's uniform buffer of a constant block (floats at offset of the frame's constants),
// copied there at the uniform buffer alignment once per frame. Offset 0 holds zeros (draws without constants).
uint32_t Device::Impl::stageConstants(const render::Frame& frame, uint32_t offset, uint32_t floats)
{
    if (offset == render::NoConstants || !floats)
        return 0;
    const uint64_t key = uint64_t(offset) << 16 | floats;
    auto it = staged.find(key);
    if (it != staged.end())
        return it->second;
    const uint32_t alignFloats = uint32_t(uboAlign) / 4;
    const uint32_t at = uint32_t((staging.size() + alignFloats - 1) / alignFloats * alignFloats);
    staging.resize(at + floats, 0.0f);
    const uint32_t available = offset < frame.constantCount ? std::min(floats, frame.constantCount - offset) : 0;
    memcpy(&staging[at], frame.constants + offset, size_t(available) * 4);
    staged.emplace(key, at * 4);
    return at * 4;
}

// Before the frame's draws: its vertex arena into the slot's GL buffer; its constant blocks into the slot's uniform
// buffer, at the alignment, in one upload each.
void Device::Impl::uploadFrameData(const render::Frame& frame, uint32_t slot)
{
    const uint64_t start = statsOn ? ticksUs() : 0;
    struct Done
    {
        Device::Impl& impl;
        uint64_t start;
        ~Done()
        {
            if (impl.statsOn)
                Device::Impl::cx().stats.uploadUs += ticksUs() - start;
        }
    } done{ *this, start };
    lastBuffer = nullptr;
    arenaBytes = 0;
    if (vbo && frame.vertexBytes)
    {
        arenaName = arenaBuffers[slot];
        arenaBase = frame.vertices;
        arenaBytes = frame.vertexBytes;
        bindArray(arenaName);
        gl.BufferData(GL_ARRAY_BUFFER, GLsizeiptr(arenaBytes), arenaBase, GL_STREAM_DRAW);
        cx().stats.arenaBytes += arenaBytes;
    }
    if (!ubo)
        return;
    staged.clear();
    staging.assign(ZeroBlockFloats, 0.0f);
    for (uint32_t i = 0; i < frame.drawCount; ++i)
    {
        const render::DrawCall& d = frame.draws[i];
        if (!d.count)
            continue;
        const render::VertexProgramInfo& v = render::vertexProgram(render::VertexProgram(d.state.vertexProgram));
        const render::FragmentProgramInfo& f = render::fragmentProgram(render::FragmentProgram(d.state.fragmentProgram));
        if (v.fieldCount)
            stageConstants(frame, d.vertexConstants, v.constantFloats);
        if (f.fieldCount)
            stageConstants(frame, d.fragmentConstants, f.constantFloats);
    }
    constantName = constantBuffers[slot];
    gl.BindBuffer(UniformBuffer, constantName);
    gl.BufferData(UniformBuffer, GLsizeiptr(staging.size() * 4), staging.data(), GL_STREAM_DRAW);
    cx().stats.constantBytes += staging.size() * 4;
    boundBlock[0] = boundBlock[1] = ~0u;
}

void Device::Impl::setArrays(uint32_t mask)
{
    const uint32_t changed = mask ^ cx().state.arrays;
    for (uint32_t i = 0; changed >> i; ++i)
    {
        if (!(changed & (1u << i)))
            continue;
        if (mask & (1u << i))
            gl.EnableVertexAttribArray(i);
        else
            gl.DisableVertexAttribArray(i);
    }
    cx().state.arrays = mask;
}

// ---- Render thread: programs ---------------------------------------------------------------------------------------

// The linked pair of a draw, made at its first use. Attributes are bound to their usage index; samplers uTex<n> to
// unit n. A pair that does not link is kept as failed and its draws are skipped.
Program* Device::Impl::program(uint8_t vertexProgram, uint8_t fragmentProgram, uint32_t v)
{
    const uint32_t key = uint32_t(vertexProgram) | uint32_t(fragmentProgram) << 8 | v << 16;
    if (cx().lastProgramKey == key && cx().lastProgram)
        return cx().lastProgram;
    auto it = cx().programs.find(key);
    if (it != cx().programs.end())
    {
        cx().lastProgramKey = key;
        cx().lastProgram = &it->second;
        return &it->second;
    }
    Program& p = cx().programs[key];
    const bool clip = (vertexProgram & 0x80) != 0;
    vertexProgram &= 0x7f;
    const GLuint vertexShader = vertexProgram < render::VpCount
                              ? (clip ? clipShaders[vertexProgram] : vertexShaders[vertexProgram]) : 0;
    if (vertexProgram >= render::VpCount || fragmentProgram >= render::FpCount || !vertexShader)
        return &p;
    const render::FragmentProgram fp = render::FragmentProgram(fragmentProgram);
    const render::FragmentProgramInfo& finfo = render::fragmentProgram(fp);
    const uint32_t fragmentKey = uint32_t(fragmentProgram) | v << 8;
    const bool timed = perf::hitch() || statsOn;
    const uint32_t start = timed ? perf::now() : 0;
    // The driver's binary from the program list, when it takes it back.
    bool fromBinary = false;
    std::shared_ptr<const ProgramEntry> listedEntry;
    {
        std::lock_guard<std::mutex> guard(programEntriesMutex);
        const auto listed = programEntries.find(key);
        if (listed != programEntries.end())
            listedEntry = listed->second;
    }
    if (programBinaries && listedEntry && !listedEntry->binary.empty())
    {
        const ProgramEntry& e = *listedEntry;
        p.id = gl.CreateProgram();
        gl.ProgramBinary(p.id, GLenum(e.format), e.binary.data(), GLsizei(e.binary.size()));
        GLint linked = 0;
        gl.GetProgramiv(p.id, GL_LINK_STATUS, &linked);
        if (linked)
        {
            fromBinary = true;
            ++programsFromBinary;
        }
        else
        {
            // A driver that no longer takes it: compiled from the source below, and its new binary kept.
            while (gl.GetError() != GL_NO_ERROR)
            {
            }
            gl.DeleteProgram(p.id);
            p.id = 0;
        }
    }
    if (!fromBinary)
    {
        auto fs = cx().fragmentShaders.find(fragmentKey);
        if (fs == cx().fragmentShaders.end())
        {
            char name[64];
            snprintf(name, sizeof(name), "%s%s", finfo.name,
                     v == 1 ? "_atest" : render::factorSuffix(render::FactorOutput(v >= 2 ? v - 1 : 0)));
            fs = cx().fragmentShaders.emplace(fragmentKey, compile(GL_FRAGMENT_SHADER, gles::fragmentSource(fp, v, ubo), name)).first;
        }
        if (!fs->second)
            return &p;
        p.id = gl.CreateProgram();
        gl.AttachShader(p.id, vertexShader);
        gl.AttachShader(p.id, fs->second);
        for (uint32_t u = 0; u < render::UsageCount; ++u)
            gl.BindAttribLocation(p.id, u, render::inputName(render::Usage(u)));
        if (programBinaries && !programListPath.empty())
            gl.ProgramParameteri(p.id, ProgramBinaryRetrievableHint, GL_TRUE);
        gl.LinkProgram(p.id);
        GLint linked = 0;
        gl.GetProgramiv(p.id, GL_LINK_STATUS, &linked);
        if (!linked)
        {
            char log[2048] = {};
            gl.GetProgramInfoLog(p.id, sizeof(log) - 1, nullptr, log);
            logError("gles: programs %s and %s (variant %u) do not link: %s",
                     render::vertexProgram(render::VertexProgram(vertexProgram)).name, finfo.name, v, log);
            gl.DeleteProgram(p.id);
            p.id = 0;
            return &p;
        }
        keepProgram(key, p.id);
    }
    if (timed)
    {
        const uint32_t us = perf::now() - start;
        if (perf::hitch())
        {
            perf::renderPart(perf::RenderProgramCreates, 1);
            perf::renderPart(perf::RenderProgramCreateUs, us);
            perf::renderPart(perf::RenderPrograms, us);
            hitchProgramUs += us;
        }
        ++createdPrograms;
        createdProgramUs += us;
        createdProgramMaxUs = std::max<uint64_t>(createdProgramMaxUs, us);
    }
    for (uint32_t u = 0; u < render::UsageCount; ++u)
        if (gl.GetAttribLocation(p.id, render::inputName(render::Usage(u))) >= 0)
            p.attributes |= uint16_t(1u << u);
    const auto location = [&p](const render::UniformField& f) {
        GLint l = -1;
        if (f.count > 4)
        {
            const std::string element = std::string(f.name) + "[0]";
            l = gl.GetUniformLocation(p.id, element.c_str());
        }
        return l >= 0 ? l : gl.GetUniformLocation(p.id, f.name);
    };
    const render::VertexProgramInfo& vinfo = render::vertexProgram(render::VertexProgram(vertexProgram));
    p.activeVertexCount = 0;
    for (uint32_t i = 0; i < 16; ++i)
    {
        p.vertexFields[i] = i < vinfo.fieldCount ? location(vinfo.fields[i]) : -1;
        if (p.vertexFields[i] >= 0)
        {
            const render::UniformField& f = vinfo.fields[i];
            p.activeVertexFields[p.activeVertexCount++] = { p.vertexFields[i], uint16_t(f.offset), uint16_t(f.count) };
        }
    }
    p.activeFragmentCount = 0;
    for (uint32_t i = 0; i < 8; ++i)
    {
        p.fragmentFields[i] = i < finfo.fieldCount ? location(finfo.fields[i]) : -1;
        if (p.fragmentFields[i] >= 0)
        {
            const render::UniformField& f = finfo.fields[i];
            p.activeFragmentFields[p.activeFragmentCount++] = { p.fragmentFields[i], uint16_t(f.offset), uint16_t(f.count) };
        }
    }
    // uAlphaTest leads every fragment block (render.h), though the clear's field table leaves it out.
    p.pixel = gl.GetUniformLocation(p.id, "uPixel");
    useProgram(p.id);
    for (uint32_t s = 0; s < finfo.samplers; ++s)
    {
        char sampler[8] = "uTex0";
        sampler[4] = char('0' + s);
        const GLint l = gl.GetUniformLocation(p.id, sampler);
        if (l >= 0)
            gl.Uniform1i(l, GLint(s));
    }
    if (ubo)
    {
        const GLuint vertexBlock = gl.GetUniformBlockIndex(p.id, "VertexConstants");
        const GLuint fragmentBlock = gl.GetUniformBlockIndex(p.id, "FragmentConstants");
        if (vertexBlock != InvalidIndex)
            gl.UniformBlockBinding(p.id, vertexBlock, 0);
        if (fragmentBlock != InvalidIndex)
            gl.UniformBlockBinding(p.id, fragmentBlock, 1);
    }
    p.ok = true;
    cx().lastProgramKey = key;
    cx().lastProgram = &p;
    return &p;
}

// ---- Render thread: the program list ------------------------------------------------------------------------------

namespace
{

const char ProgramListMagic[8] = { 'N', 'F', 'S', 'U', 'G', 'L', 'P', '1' };

bool readWord(FILE* f, uint32_t& value)
{
    return fread(&value, sizeof(value), 1, f) == 1;
}

}

// The list's programs: keys, and binaries when the stamp is this build's and driver's (else the keys alone).
void Device::Impl::loadProgramList()
{
    FILE* f = fopen(programListPath.c_str(), "rb");
    if (!f)
    {
        logInfo("gles: program list %s not found: programs are linked at their first draw and listed",
                programListPath.c_str());
        return;
    }
    char magic[8] = {};
    uint32_t stampLength = 0, count = 0;
    bool ok = fread(magic, sizeof(magic), 1, f) == 1 && memcmp(magic, ProgramListMagic, sizeof(magic)) == 0
           && readWord(f, stampLength) && stampLength < 4096;
    std::string stamp(ok ? stampLength : 0, '\0');
    ok = ok && (!stampLength || fread(&stamp[0], stampLength, 1, f) == 1) && readWord(f, count) && count < 65536;
    const bool sameStamp = ok && stamp == programListStamp;
    uint32_t read = 0, binaries = 0;
    for (uint32_t i = 0; ok && i < count; ++i)
    {
        uint32_t key = 0, format = 0, length = 0;
        if (!readWord(f, key) || !readWord(f, format) || !readWord(f, length) || length > 4 * 1024 * 1024)
            break;
        auto e = std::make_shared<ProgramEntry>();
        e->key = key;
        if (length)
        {
            std::vector<uint8_t> data(length);
            if (fread(data.data(), length, 1, f) != 1)
                break;
            if (sameStamp && programBinaries)
            {
                e->format = format;
                e->binary = std::move(data);
                ++binaries;
            }
        }
        {
            std::lock_guard<std::mutex> guard(programEntriesMutex);
            programEntries[key] = e;
        }
        ++read;
    }
    fclose(f);
    if (!ok)
        logInfo("gles: program list %s is not a program list: replaced", programListPath.c_str());
    else
        logInfo("gles: program list %s: %u programs, %u binaries%s", programListPath.c_str(), unsigned(read),
                unsigned(binaries), sameStamp ? "" : " (the binaries are of another build or driver: compiled again)");
    // Binaries dropped or entries lost: the file is rewritten.
    programListDirty = !ok || !sameStamp || read != count;
}

// Every listed program linked now, before the game's first frame.
void Device::Impl::warmPrograms()
{
    const uint64_t start = ticksUs();
    loadProgramList();
    std::vector<uint32_t> keys;
    {
        std::lock_guard<std::mutex> guard(programEntriesMutex);
        keys.reserve(programEntries.size());
        for (const auto& e : programEntries)
            keys.push_back(e.first);
    }
    const uint32_t fromBinaryBefore = programsFromBinary;
    uint32_t linked = 0;
    for (uint32_t key : keys)
    {
        const Program* p = program(uint8_t(key), uint8_t(key >> 8), key >> 16);
        if (p->ok)
            ++linked;
    }
    // Linking set programs outside the GL state cache.
    cx().state.program = ~0u;
    gl.UseProgram(0);
    createdPrograms = 0;
    createdProgramUs = createdProgramMaxUs = 0;
    if (!keys.empty())
        logInfo("gles: program list: %u of %u programs linked in %.0f ms (%u from the driver's binaries)",
                unsigned(linked), unsigned(keys.size()), (ticksUs() - start) / 1000.0,
                unsigned(programsFromBinary - fromBinaryBefore));
    programListSavedUs = ticksUs();
    if (programListDirty)
        saveProgramList(false);
}

// A program just linked from source: listed, with the driver's binary of it.
void Device::Impl::keepProgram(uint32_t key, GLuint id)
{
    if (programListPath.empty())
        return;
    auto e = std::make_shared<ProgramEntry>();
    e->key = key;
    if (programBinaries)
    {
        GLint length = 0;
        gl.GetProgramiv(id, ProgramBinaryLength, &length);
        if (length > 0)
        {
            e->binary.resize(size_t(length));
            GLsizei got = 0;
            GLenum format = 0;
            gl.GetProgramBinary(id, length, &got, &format, e->binary.data());
            if (got > 0)
            {
                e->binary.resize(size_t(got));
                e->format = format;
            }
            else
            {
                e->binary.clear();
            }
        }
    }
    {
        std::lock_guard<std::mutex> guard(programEntriesMutex);
        programEntries[key] = e;
        programListDirty = true;
    }
}

// The list written whole (a new file, then renamed over the old one) by a writer thread, or by this one with wait.
void Device::Impl::saveProgramList(bool wait)
{
    if (programListPath.empty() || !programListDirty)
        return;
    programListDirty = false;
    programListSavedUs = ticksUs();
    std::vector<std::shared_ptr<const ProgramEntry>> entries;
    {
        std::lock_guard<std::mutex> guard(programEntriesMutex);
        entries.reserve(programEntries.size());
        for (const auto& e : programEntries)
            entries.push_back(e.second);
    }
    const std::string path = programListPath, stamp = programListStamp;
    auto write = [this, path, stamp, entries]() {
        std::lock_guard<std::mutex> guard(programWriteMutex);
        const std::string temporary = path + ".new";
        FILE* f = fopen(temporary.c_str(), "wb");
        if (!f)
        {
            logInfo("gles: program list %s cannot be written", temporary.c_str());
            return;
        }
        const uint32_t stampLength = uint32_t(stamp.size()), count = uint32_t(entries.size());
        bool ok = fwrite(ProgramListMagic, sizeof(ProgramListMagic), 1, f) == 1
               && fwrite(&stampLength, 4, 1, f) == 1 && fwrite(stamp.data(), stampLength, 1, f) == 1
               && fwrite(&count, 4, 1, f) == 1;
        for (const auto& e : entries)
        {
            const uint32_t length = uint32_t(e->binary.size());
            ok = ok && fwrite(&e->key, 4, 1, f) == 1 && fwrite(&e->format, 4, 1, f) == 1
              && fwrite(&length, 4, 1, f) == 1 && (!length || fwrite(e->binary.data(), length, 1, f) == 1);
        }
        ok = fflush(f) == 0 && ok;
        fsync(fileno(f));
        ok = fclose(f) == 0 && ok;
        if (ok && rename(temporary.c_str(), path.c_str()) != 0)
            ok = false;
        if (!ok)
            remove(temporary.c_str());
    };
    if (wait)
        write();
    else
        std::thread(write).detach();
}

// ---- Render thread: textures and targets ---------------------------------------------------------------------------

// The texture's GL object, with storage for a target and the current writes uploaded otherwise.
void Device::Impl::prepareTexture(Texture* t)
{
    const render::TextureDesc& d = t->desc;
    const GLenum target = d.cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
    if (!t->name)
    {
        gl.GenTextures(1, &t->name);
        if (d.target)
        {
            bindTexture(0, target, t->name, true);
            if (d.cube)
                for (GLenum face = 0; face < 6; ++face)
                    gl.TexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, 0, GL_RGBA, d.width, d.height, 0, GL_RGBA,
                                  GL_UNSIGNED_BYTE, nullptr);
            else
                gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, d.width, d.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            if (es3)
                gl.TexParameteri(target, TextureMaxLevel, 0);
            // One level: a filter without mipmaps, or ES 2 samples it as incomplete (black).
            gl.TexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            gl.TexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            gl.TexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl.TexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            t->applied = render::Sampler{ render::AddressClamp, render::AddressClamp, 3, render::MipNone };
            t->format = GL_RGBA;
            t->type = GL_UNSIGNED_BYTE;
            if (current == &auxCtx)
                ++auxUploads;
        }
    }
    if (!d.target && t->writes.load(std::memory_order_acquire) != t->uploaded)
    {
        const uint64_t start = hitchOn ? ticksUs() : 0;
        uploadTexture(t);
        if (hitchOn)
            hitchUploadUs += ticksUs() - start;
    }
}

// BC1 without transparent texels as RGB565, with them RGBA5551 (its alpha is one bit); the rest RGBA8.
static void uploadFormat(const Texture* t, GLenum* format, GLenum* type)
{
    const render::TextureDesc& d = t->desc;
    *format = GL_RGBA;
    *type = GL_UNSIGNED_BYTE;
    if (d.format == texture::FormatBC1)
    {
        bool opaque = true;
        for (uint32_t level = 0; level < d.levels && level < 16; ++level)
            opaque = opaque && t->levelAlpha[level].load(std::memory_order_relaxed) == 255;
        *format = opaque ? GL_RGB : GL_RGBA;
        *type = opaque ? GL_UNSIGNED_SHORT_5_6_5 : GL_UNSIGNED_SHORT_5_5_5_1;
    }
}

// Every face and level of the texture's Direct3D bytes in the upload's format, one after another; offsets[face * 16 +
// level] where each starts. No GL: any thread (the render thread, or the gles_split helper ahead of the frame).
static void decodeTexture(const Texture* t, GLenum type, std::vector<uint8_t>& out, uint32_t offsets[6 * 16])
{
    const render::TextureDesc& d = t->desc;
    const uint32_t faces = d.cube ? 6 : 1;
    const uint32_t bytesPerTexel = type == GL_UNSIGNED_BYTE ? 4 : 2;
    size_t total = 0;
    for (uint32_t face = 0; face < faces; ++face)
        for (uint32_t level = 0; level < d.levels && level < 16; ++level)
        {
            offsets[face * 16 + level] = uint32_t(total);
            total += size_t(texture::levelDim(d.width, level)) * texture::levelDim(d.height, level) * bytesPerTexel;
        }
    out.resize(total);
    static thread_local std::vector<uint32_t> rgba;
    for (uint32_t face = 0; face < faces; ++face)
    {
        for (uint32_t level = 0; level < d.levels && level < 16; ++level)
        {
            const uint32_t w = texture::levelDim(d.width, level), h = texture::levelDim(d.height, level);
            const uint8_t* src = t->source.data() + face * t->faceBytes + t->levelOffsets[level];
            const uint32_t pitch = texture::levelPitch(d.format, d.width, level);
            uint8_t* dst = out.data() + offsets[face * 16 + level];
            uint32_t* texels = type == GL_UNSIGNED_BYTE ? reinterpret_cast<uint32_t*>(dst) : nullptr;
            if (!texels)
            {
                rgba.resize(size_t(w) * h);
                texels = rgba.data();
            }
            if (d.format == texture::FormatARGB8888)
            {
                // Bytes B, G, R, A to R, G, B, A.
                for (uint32_t y = 0; y < h; ++y)
                {
                    const uint8_t* row = src + y * pitch;
                    uint32_t* line = texels + size_t(y) * w;
                    for (uint32_t x = 0; x < w; ++x)
                        line[x] = uint32_t(row[x * 4 + 2]) | uint32_t(row[x * 4 + 1]) << 8 | uint32_t(row[x * 4]) << 16
                                | uint32_t(row[x * 4 + 3]) << 24;
                }
            }
            else
            {
                texture::decodeLevel(d.format, d.width, d.height, level, src, pitch, texels);
            }
            if (type != GL_UNSIGNED_BYTE)
            {
                uint16_t* out16 = reinterpret_cast<uint16_t*>(dst);
                const bool rgb565 = type == GL_UNSIGNED_SHORT_5_6_5;
                for (size_t i = 0; i < size_t(w) * h; ++i)
                {
                    const uint32_t c = texels[i];
                    const uint32_t r = c & 0xff, g = (c >> 8) & 0xff, b = (c >> 16) & 0xff, a = c >> 24;
                    out16[i] = rgb565 ? uint16_t((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3))
                                      : uint16_t((r >> 3) << 11 | (g >> 3) << 6 | (b >> 3) << 1 | (a >= 128 ? 1 : 0));
                }
            }
        }
    }
}

void Device::Impl::uploadTexture(Texture* t)
{
    const uint32_t writes = t->writes.load(std::memory_order_acquire);
    GLenum format, type;
    uploadFormat(t, &format, &type);
    const bool timed = perf::timed();
    const uint32_t start = timed ? perf::now() : 0;
    uint32_t offsets[6 * 16];
    static thread_local std::vector<uint8_t> uploadScratch;
    decodeTexture(t, type, uploadScratch, offsets);
    uploadLevels(t, writes, format, type, uploadScratch.data(), offsets);
    if (timed)
        perf::upload(perf::UploadWorkerUs, perf::now() - start);
}

// The decoded levels into the texture's GL object (render thread).
void Device::Impl::uploadLevels(Texture* t, uint32_t writes, GLenum format, GLenum type, const uint8_t* data,
                                const uint32_t offsets[6 * 16])
{
    const render::TextureDesc& d = t->desc;
    const GLenum target = d.cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
    const bool respecify = t->format != format || t->type != type;
    bindTexture(0, target, t->name, true);
    const uint32_t faces = d.cube ? 6 : 1;
    for (uint32_t face = 0; face < faces; ++face)
    {
        const GLenum image = d.cube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : GL_TEXTURE_2D;
        for (uint32_t level = 0; level < d.levels && level < 16; ++level)
        {
            const uint32_t w = texture::levelDim(d.width, level), h = texture::levelDim(d.height, level);
            const void* pixels = data + offsets[face * 16 + level];
            if (respecify)
                gl.TexImage2D(image, GLint(level), GLint(format), GLsizei(w), GLsizei(h), 0, format, type, pixels);
            else
                gl.TexSubImage2D(image, GLint(level), 0, 0, GLsizei(w), GLsizei(h), format, type, pixels);
        }
    }
    if (current == &auxCtx)
        ++auxUploads;
    if (respecify)
    {
        // A partial chain: ES 3 limits sampling to its levels; ES 2 samples it without mipmaps (draw()).
        uint32_t full = 1;
        while ((d.width >> full) || (d.height >> full))
            ++full;
        t->mipComplete = d.levels >= full;
        if (es3)
            gl.TexParameteri(target, TextureMaxLevel, GLint(d.levels ? d.levels - 1 : 0));
        t->format = format;
        t->type = type;
        // Until a draw sets its own: filtered, no mipmaps, clamped.
        gl.TexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        gl.TexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl.TexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl.TexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        t->applied = render::Sampler{ render::AddressClamp, render::AddressClamp, 3, render::MipNone };
    }
    t->uploaded = writes;
    if (perf::timed())
        perf::upload(perf::UploadLevels, d.levels * faces);
}

GLuint Device::Impl::renderbuffer(Depth* d)
{
    GLuint& rb = (pipeline && current == &auxCtx) ? d->auxName : d->name;
    if (!rb)
    {
        gl.GenRenderbuffers(1, &rb);
        gl.BindRenderbuffer(GL_RENDERBUFFER, rb);
        gl.RenderbufferStorage(GL_RENDERBUFFER, depth24 ? Depth24 : GL_DEPTH_COMPONENT16, d->width, d->height);
    }
    return rb;
}

// The framebuffer of a colour target (a cube face) and a depth, made at first use. A depth of another size than the
// colour cannot be attached in ES 2: such a framebuffer gets a depth of its own, which other targets do not share.
GLuint Device::Impl::framebuffer(Texture* color, GLuint name, uint32_t face, Depth* depth, uint32_t width,
                                 uint32_t height)
{
    const GLuint depthName = depth ? renderbuffer(depth) : 0;
    for (const Framebuffer& f : cx().framebuffers)
        if (f.color == name && f.face == face && f.depth == depthName)
            return f.id;
    Framebuffer f = { name, uint8_t(face), depthName, 0, 0 };
    gl.GenFramebuffers(1, &f.id);
    bindFramebuffer(f.id);
    gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                            color->desc.cube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : GL_TEXTURE_2D, name, 0);
    if (depth && (depth->width != width || depth->height != height))
    {
        static uint32_t logs = 0;
        if (logs++ < 8)
            logInfo("gles: depth %ux%u with a %ux%u target: the target gets a depth of its own", unsigned(depth->width),
                    unsigned(depth->height), unsigned(width), unsigned(height));
        gl.GenRenderbuffers(1, &f.ownDepth);
        gl.BindRenderbuffer(GL_RENDERBUFFER, f.ownDepth);
        gl.RenderbufferStorage(GL_RENDERBUFFER, depth24 ? Depth24 : GL_DEPTH_COMPONENT16, GLsizei(width), GLsizei(height));
        gl.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, f.ownDepth);
    }
    else if (depth)
    {
        gl.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depthName);
    }
    const GLenum status = gl.CheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE)
        logError("gles: framebuffer %ux%u (cube %d, depth %s) incomplete: 0x%04x", width, height, color->desc.cube,
                 depth ? "yes" : "no", status);
    cx().framebuffers.push_back(f);
    return f.id;
}

// The GL objects of released resources, taken from the game thread's lists.
Device::Impl::Garbage Device::Impl::takeGarbage()
{
    Garbage g;
    LockGuard guard(garbageLock);
    g.textures.swap(garbageTextures);
    g.renderbuffers.swap(garbageRenderbuffers);
    g.buffers.swap(garbageBuffers);
    return g;
}

// This context's framebuffers that use released objects, and its caches of them. Every context purges before the
// objects are deleted, as names are reused.
void Device::Impl::purgeGarbage(const Garbage& g)
{
    if (!g.buffers.empty())
    {
        bindVao(0);
        for (GLuint name : g.buffers)
        {
            if (cx().boundArray == name)
                bindArray(0);
            if (cx().boundElement == name)
                bindElement(0);
        }
        if (!cx().vaos.empty())
        {
            const std::unordered_set<GLuint> dead(g.buffers.begin(), g.buffers.end());
            for (auto it = cx().vaos.begin(); it != cx().vaos.end();)
            {
                const bool gone = dead.count(it->first.vb) || (it->first.ib && dead.count(it->first.ib));
                if (gone)
                {
                    gl.DeleteVertexArrays(1, &it->second);
                    it = cx().vaos.erase(it);
                    ++cx().vaoGeneration;
                }
                else
                {
                    ++it;
                }
            }
        }
    }
    if (g.textures.empty() && g.renderbuffers.empty())
        return;
    size_t kept = 0;
    for (size_t i = 0; i < cx().framebuffers.size(); ++i)
    {
        Framebuffer& f = cx().framebuffers[i];
        const bool dead = std::find(g.textures.begin(), g.textures.end(), f.color) != g.textures.end()
                       || (f.depth && std::find(g.renderbuffers.begin(), g.renderbuffers.end(), f.depth)
                                      != g.renderbuffers.end());
        if (!dead)
        {
            cx().framebuffers[kept++] = f;
            continue;
        }
        if (cx().state.framebuffer == f.id)
            bindFramebuffer(0);
        gl.DeleteFramebuffers(1, &f.id);
        if (f.ownDepth)
            gl.DeleteRenderbuffers(1, &f.ownDepth);
    }
    cx().framebuffers.resize(kept);
    for (GLuint name : g.textures)
        for (uint32_t u = 0; u < render::MaxSamplers; ++u)
            if (cx().state.textures[u] == name)
                cx().state.textures[u] = 0;
}

void Device::Impl::deleteGarbage(const Garbage& g)
{
    if (!g.buffers.empty())
        gl.DeleteBuffers(GLsizei(g.buffers.size()), g.buffers.data());
    if (!g.textures.empty())
        gl.DeleteTextures(GLsizei(g.textures.size()), g.textures.data());
    if (!g.renderbuffers.empty())
        gl.DeleteRenderbuffers(GLsizei(g.renderbuffers.size()), g.renderbuffers.data());
}

void Device::Impl::collectGarbage(bool all)
{
    Garbage g = takeGarbage();
    if (!spreadDeletes)
    {
        purgeGarbage(g);
        deleteGarbage(g);
        return;
    }
    backlog.textures.insert(backlog.textures.end(), g.textures.begin(), g.textures.end());
    backlog.renderbuffers.insert(backlog.renderbuffers.end(), g.renderbuffers.begin(), g.renderbuffers.end());
    backlog.buffers.insert(backlog.buffers.end(), g.buffers.begin(), g.buffers.end());
    // At a frame's start: a few, within DeleteFrameUs; all of them when the backlog grows large.
    const uint64_t DeleteFrameUs = 1000;
    deleteBacklog(ticksUs() + DeleteFrameUs, all || backlog.size() > 1024);
}

// gles_spread_deletes: the backlog's objects in chunks, purged and deleted together, until untilUs (one chunk at
// least) or all of them. A name is reused only after its delete, so the caches stay right while it waits.
uint32_t Device::Impl::deleteBacklog(uint64_t untilUs, bool all)
{
    const size_t Chunk = 16;
    uint32_t deleted = 0;
    const uint64_t start = ticksUs();
    while (backlog.size())
    {
        Garbage g;
        const auto take = [Chunk](std::vector<GLuint>& from, std::vector<GLuint>& to) {
            const size_t n = std::min(Chunk, from.size());
            to.assign(from.end() - long(n), from.end());
            from.resize(from.size() - n);
        };
        take(backlog.textures, g.textures);
        take(backlog.renderbuffers, g.renderbuffers);
        take(backlog.buffers, g.buffers);
        purgeGarbage(g);
        deleteGarbage(g);
        deleted += uint32_t(g.size());
        if (!all && ticksUs() >= untilUs)
            break;
    }
    if (deleted)
    {
        const uint64_t us = ticksUs() - start;
        earlyStats.deletes += deleted;
        earlyStats.deleteUs += us;
    }
    return deleted;
}

// ---- Render thread: work moved off the frames (gles_early, gles_spread_deletes) -----------------------------------

namespace
{

// The system's available memory in MB (MemAvailable), or ~0u when unknown.
uint32_t availableMb()
{
    FILE* f = fopen("/proc/meminfo", "r");
    if (!f)
        return ~0u;
    char line[128];
    uint32_t mb = ~0u;
    while (fgets(line, sizeof(line), f))
    {
        unsigned long kb = 0;
        if (sscanf(line, "MemAvailable: %lu kB", &kb) == 1)
        {
            mb = uint32_t(kb / 1024);
            break;
        }
    }
    fclose(f);
    return mb;
}

// A texture's decoded bytes (BC1 as 16 bits per texel, the rest 32), for the cost estimate.
uint64_t decodedBytes(const Texture* t)
{
    const render::TextureDesc& d = t->desc;
    uint64_t texels = 0;
    for (uint32_t level = 0; level < d.levels && level < 16; ++level)
        texels += uint64_t(texture::levelDim(d.width, level)) * texture::levelDim(d.height, level);
    return texels * (d.format == texture::FormatBC1 ? 2 : 4) * (d.cube ? 6 : 1);
}

}

// Game thread: a texture's first write queues it.
void Device::Impl::earlyQueueTexture(Texture* t)
{
    if (t->desc.target || t->earlySeen.load(std::memory_order_relaxed) || t->earlySeen.exchange(true))
        return;
    std::lock_guard<std::mutex> guard(earlyMutex);
    earlyQueue.push_back(EarlyItem{ t, false });
    t->earlyQueued = true;
    earlyCount.fetch_add(1, std::memory_order_relaxed);
}

// Game thread, before an object is freed: out of the queue, and not in the render thread's hands.
void Device::Impl::earlyForget(void* object, bool* queued)
{
    std::unique_lock<std::mutex> guard(earlyMutex);
    if (*queued)
    {
        for (auto it = earlyQueue.begin(); it != earlyQueue.end(); ++it)
            if (it->object == object)
            {
                earlyQueue.erase(it);
                earlyCount.fetch_sub(1, std::memory_order_relaxed);
                break;
            }
        *queued = false;
    }
    earlyIdle.wait(guard, [this, object] { return earlyBusy != object; });
}

bool Device::Impl::earlyStep(uint64_t untilUs, bool any)
{
    const uint64_t now = ticksUs();
    if (!earlyMemCheckUs || now - earlyMemCheckUs > 1000000)
    {
        earlyMemCheckUs = now;
        const bool low = availableMb() < earlyMinFreeMb;
        if (low != earlyMemLow)
            logInfo("gles: gles_early %s: %u MB available", low ? "paused" : "resumed", unsigned(availableMb()));
        earlyMemLow = low;
    }
    if (earlyMemLow)
        return false;
    const uint32_t EarlyTextureQuietMs = 30, EarlyBufferQuietMs = 250;
    const uint32_t ms = uint32_t(SDL_GetTicks());
    void* object = nullptr;
    bool isBuffer = false;
    uint64_t bytes = 0;
    {
        std::lock_guard<std::mutex> guard(earlyMutex);
        for (size_t i = 0; i < earlyQueue.size() && i < 64; ++i)
        {
            const EarlyItem item = earlyQueue[i];
            if (item.buffer)
            {
                const Buffer* b = static_cast<const Buffer*>(item.object);
                if (ms - b->createdMs < EarlyBufferQuietMs)
                    continue;
                bytes = b->size;
            }
            else
            {
                const Texture* t = static_cast<const Texture*>(item.object);
                if (ms - t->lastWriteMs.load(std::memory_order_relaxed) < EarlyTextureQuietMs)
                    continue;
                bytes = decodedBytes(t);
            }
            // The oldest ready one whose estimated cost fits.
            const double estimate = std::max(150.0, double(bytes) * earlyUsPerByte);
            if (!any && double(now) + estimate > double(untilUs))
                continue;
            object = item.object;
            isBuffer = item.buffer;
            earlyQueue.erase(earlyQueue.begin() + long(i));
            earlyCount.fetch_sub(1, std::memory_order_relaxed);
            if (isBuffer)
                static_cast<Buffer*>(object)->earlyQueued = false;
            else
                static_cast<Texture*>(object)->earlyQueued = false;
            earlyBusy = object;
            break;
        }
    }
    if (!object)
        return false;
    const uint64_t start = ticksUs();
    bool made = false;
    bool madeBuffer = false;
    if (isBuffer)
    {
        Buffer* b = static_cast<Buffer*>(object);
        const uint32_t writes = b->writes.load(std::memory_order_acquire);
        // Static buffers only (written once at most): the others take client arrays.
        if (staticBuffers && writes <= 1 && (!b->name || b->uploaded != writes))
        {
            staticUpload(b);
            made = true;
            madeBuffer = true;
        }
    }
    else
    {
        Texture* t = static_cast<Texture*>(object);
        if (!t->name || t->writes.load(std::memory_order_acquire) != t->uploaded)
        {
            prepareTexture(t);
            made = true;
        }
    }
    const uint64_t us = ticksUs() - start;
    {
        std::lock_guard<std::mutex> guard(earlyMutex);
        earlyBusy = nullptr;
        if (made)
        {
            if (madeBuffer)
                ++earlyStats.buffers;
            else
                ++earlyStats.textures;
            earlyStats.bytes += bytes;
            earlyStats.uploadUs += us;
            earlyStats.maxUs = std::max(earlyStats.maxUs, uint32_t(us));
            if (bytes >= 4096)
                earlyUsPerByte = earlyUsPerByte * 0.875 + 0.125 * (double(us) / double(bytes));
        }
    }
    earlyIdle.notify_all();
    return true;
}

// Idle: the first ready object whatever its cost, then those that fit.
uint32_t Device::Impl::earlyWork(uint64_t untilUs, bool idle)
{
    uint32_t steps = 0;
    while (earlyCount.load(std::memory_order_relaxed) && ticksUs() < untilUs && earlyStep(untilUs, idle && !steps))
        ++steps;
    return steps;
}

// After a game frame's swap: the frame period less the longest recent work and a margin, for the backlogs.
void Device::Impl::slackWork(uint32_t workUs, uint32_t vblanks)
{
    recentWorkUs[recentWorkAt++ % 16] = workUs;
    const bool mainEarly = early && !pipeline;
    if (!mainEarly && !spreadDeletes)
        return;
    if (!(mainEarly && earlyCount.load(std::memory_order_relaxed)) && !(spreadDeletes && backlog.size()))
        return;
    uint32_t longest = 0;
    for (uint32_t w : recentWorkUs)
        longest = std::max(longest, w);
    const uint32_t MarginUs = 5000, MaxSlackUs = 6000;
    const uint32_t targetPeriod = 1000000u / std::max(30u, targetFps.load(std::memory_order_relaxed));
    const uint32_t period = std::min(refreshUs * std::max(1u, vblanks), targetPeriod);
    if (period <= longest + MarginUs)
        return;
    const uint64_t start = ticksUs();
    const uint64_t until = start + std::min(MaxSlackUs, period - longest - MarginUs);
    if (spreadDeletes)
        deleteBacklog(until, false);
    if (mainEarly)
        earlyWork(until, false);
    const uint64_t us = ticksUs() - start;
    ++earlyStats.slackRounds;
    earlyStats.slackUs += us;
    if (hitchOn)
        perf::renderPart(perf::RenderEarly, uint32_t(us));
}

// ---- Render thread: frames -----------------------------------------------------------------------------------------

void Device::Impl::draw(const render::Frame& frame, const render::DrawCall& d, const Slot::StaticRef* staticRef)
{
    const render::DrawState& s = d.state;
    const uint32_t v = variant(s);
    Program* p = program(uint8_t(s.vertexProgram | (clipPositions ? 0x80 : 0)), s.fragmentProgram, v);
    if (!p->ok)
        return;
    useProgram(p->id);
    if (p->frame != cx().drawIndex)
    {
        p->frame = cx().drawIndex;
        p->vertexConstants = p->fragmentConstants = ~0u;
        p->viewport = 0xffff;
    }

    // Constants that changed since the program's last draw of this frame.
    const render::VertexProgramInfo& vinfo = render::vertexProgram(render::VertexProgram(s.vertexProgram));
    const render::FragmentProgramInfo& finfo = render::fragmentProgram(render::FragmentProgram(s.fragmentProgram));
    if (ubo)
    {
        // The draw's blocks of the frame's uniform buffer (staged by uploadFrameData).
        if (vinfo.fieldCount)
        {
            const uint32_t at = stageConstants(frame, d.vertexConstants, vinfo.constantFloats);
            if (at != boundBlock[0])
            {
                ++cx().stats.blockBinds;
                gl.BindBufferRange(UniformBuffer, 0, constantName, GLintptr(at), GLsizeiptr(vinfo.constantFloats * 4));
                boundBlock[0] = at;
            }
        }
        if (finfo.fieldCount)
        {
            const uint32_t at = stageConstants(frame, d.fragmentConstants, finfo.constantFloats);
            if (at != boundBlock[1])
            {
                ++cx().stats.blockBinds;
                gl.BindBufferRange(UniformBuffer, 1, constantName, GLintptr(at), GLsizeiptr(finfo.constantFloats * 4));
                boundBlock[1] = at;
            }
        }
    }
    else if ((vertexOverride || d.vertexConstants != p->vertexConstants) && d.vertexConstants != render::NoConstants)
    {
        const float* c = vertexOverride ? vertexOverride : frame.constants + d.vertexConstants;
        if (p->vertexValues.size() < vinfo.constantFloats)
            p->vertexValues.assign(vinfo.constantFloats, NAN);
        if (fastDraw)
        {
            for (uint32_t i = 0; i < p->activeVertexCount; ++i)
            {
                const Program::ActiveField& f = p->activeVertexFields[i];
                float* shadow = &p->vertexValues[f.offset];
                const float* src = c + f.offset;
                if (f.count == 4)
                {
                    if (memcmp(shadow, src, 16) == 0)
                    {
                        ++cx().stats.uniformSkips;
                        continue;
                    }
                    memcpy(shadow, src, 16);
                }
                else if (f.count == 16)
                {
                    if (memcmp(shadow, src, 64) == 0)
                    {
                        ++cx().stats.uniformSkips;
                        continue;
                    }
                    memcpy(shadow, src, 64);
                }
                else
                {
                    const size_t bytes = size_t(f.count) * sizeof(float);
                    if (memcmp(shadow, src, bytes) == 0)
                    {
                        ++cx().stats.uniformSkips;
                        continue;
                    }
                    memcpy(shadow, src, bytes);
                }
                ++cx().stats.uniformCalls;
                gl.Uniform4fv(f.loc, f.count / 4, src);
            }
        }
        else
        {
            for (uint32_t i = 0; i < vinfo.fieldCount && i < 16; ++i)
            {
                const render::UniformField& f = vinfo.fields[i];
                if (p->vertexFields[i] < 0)
                    continue;
                float* shadow = &p->vertexValues[f.offset];
                if (memcmp(shadow, c + f.offset, f.count * sizeof(float)) == 0)
                {
                    ++cx().stats.uniformSkips;
                    continue;
                }
                memcpy(shadow, c + f.offset, f.count * sizeof(float));
                ++cx().stats.uniformCalls;
                gl.Uniform4fv(p->vertexFields[i], f.count / 4, c + f.offset);
            }
        }
        p->vertexConstants = vertexOverride ? ~0u : d.vertexConstants;
    }
    if (!ubo && d.fragmentConstants != p->fragmentConstants && d.fragmentConstants != render::NoConstants)
    {
        const float* c = frame.constants + d.fragmentConstants;
        if (p->fragmentValues.size() < finfo.constantFloats)
            p->fragmentValues.assign(finfo.constantFloats, NAN);
        if (fastDraw)
        {
            for (uint32_t i = 0; i < p->activeFragmentCount; ++i)
            {
                const Program::ActiveField& f = p->activeFragmentFields[i];
                float* shadow = &p->fragmentValues[f.offset];
                const float* src = c + f.offset;
                if (f.count == 4)
                {
                    if (memcmp(shadow, src, 16) == 0)
                    {
                        ++cx().stats.uniformSkips;
                        continue;
                    }
                    memcpy(shadow, src, 16);
                }
                else if (f.count == 16)
                {
                    if (memcmp(shadow, src, 64) == 0)
                    {
                        ++cx().stats.uniformSkips;
                        continue;
                    }
                    memcpy(shadow, src, 64);
                }
                else
                {
                    const size_t bytes = size_t(f.count) * sizeof(float);
                    if (memcmp(shadow, src, bytes) == 0)
                    {
                        ++cx().stats.uniformSkips;
                        continue;
                    }
                    memcpy(shadow, src, bytes);
                }
                ++cx().stats.uniformCalls;
                gl.Uniform4fv(f.loc, f.count / 4, src);
            }
        }
        else
        {
            for (uint32_t i = 0; i < finfo.fieldCount && i < 8; ++i)
            {
                const render::UniformField& f = finfo.fields[i];
                if (p->fragmentFields[i] < 0)
                    continue;
                float* shadow = &p->fragmentValues[f.offset];
                if (memcmp(shadow, c + f.offset, f.count * sizeof(float)) == 0)
                {
                    ++cx().stats.uniformSkips;
                    continue;
                }
                memcpy(shadow, c + f.offset, f.count * sizeof(float));
                ++cx().stats.uniformCalls;
                gl.Uniform4fv(p->fragmentFields[i], f.count / 4, c + f.offset);
            }
        }
        p->fragmentConstants = d.fragmentConstants;
    }

    // Viewport: the Direct3D rectangle as it is (rows are Direct3D rows), depth range, half-pixel offset.
    if (!fastDraw || d.viewport != cx().lastDrawViewport || p->viewport != d.viewport)
    {
        const render::Viewport& vp = frame.viewports[d.viewport];
        const GLint vw = GLint(vp.width + 0.5f), vh = GLint(vp.height + 0.5f);
        setViewport(GLint(vp.x + 0.5f), GLint(vp.y + 0.5f), vw, vh);
        if (cx().state.depthRange[0] != vp.minZ || cx().state.depthRange[1] != vp.maxZ)
        {
            gl.DepthRangef(vp.minZ, vp.maxZ);
            cx().state.depthRange[0] = vp.minZ;
            cx().state.depthRange[1] = vp.maxZ;
        }
        if (p->viewport != d.viewport && p->pixel >= 0)
        {
            gl.Uniform2f(p->pixel, vw > 0 ? 1.0f / float(vw) : 0.0f, vh > 0 ? 1.0f / float(vh) : 0.0f);
            p->viewport = d.viewport;
        }
        cx().lastDrawViewport = d.viewport;
    }

    // Textures (uploads first: they bind on unit 0) and their sampler modes.
    const uint32_t samplers = std::min<uint32_t>(finfo.samplers, render::MaxSamplers);
    if (pipeline)
    {
        for (uint32_t i = 0; i < samplers; ++i)
        {
            const bool cube = gles::cubeSampler(render::FragmentProgram(s.fragmentProgram), i);
            Texture* t = const_cast<Texture*>(static_cast<const Texture*>(s.textures[i]));
            const render::Sampler& sm = s.samplers[i];
            const uint32_t smBits = uint32_t(sm.addressU) | (uint32_t(sm.addressV) << 8)
                                  | (uint32_t(sm.filter) << 16) | (uint32_t(sm.mip) << 24)
                                  | (uint32_t(cube) << 31);
            if (fastDraw && t && !t->desc.target && t->desc.cube == cube
                && cx().lastBoundTex[i] == t && cx().lastBoundSam[i] == smBits)
                continue;
            if (!t || t->desc.cube != cube)
            {
                bindTexture(i, cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D, cube ? blackCube : black->name);
                bindSampler(i, 0);
                cx().lastBoundTex[i] = nullptr;
                continue;
            }
            if (current == &mainCtx && pendingAuxFence && t->desc.target && t->versioned.load(std::memory_order_relaxed))
                consumeAuxFence();
            const uint32_t sampleIdx = (current == &auxCtx && t->mainOwned.load(std::memory_order_relaxed))
                                     ? (cx().drawIndex > 3 ? cx().drawIndex - 3 : 0) : cx().drawIndex;
            bindTexture(i, cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D, sampleName(t, sampleIdx));
            bindSampler(i, samplerObject(t, sm, cube));
            if (!t->desc.target)
            {
                cx().lastBoundTex[i] = t;
                cx().lastBoundSam[i] = smBits;
            }
            else
            {
                cx().lastBoundTex[i] = nullptr;
            }
        }
    }
    else
    {
        Texture* textures[render::MaxSamplers] = {};
        for (uint32_t i = 0; i < samplers; ++i)
        {
            const bool cube = gles::cubeSampler(render::FragmentProgram(s.fragmentProgram), i);
            Texture* t = const_cast<Texture*>(static_cast<const Texture*>(s.textures[i]));
            textures[i] = t && t->desc.cube == cube ? t : nullptr;
            if (textures[i])
                prepareTexture(textures[i]);
        }
        for (uint32_t i = 0; i < samplers; ++i)
        {
            const bool cube = gles::cubeSampler(render::FragmentProgram(s.fragmentProgram), i);
            Texture* t = textures[i];
            if (!t)
            {
                bindTexture(i, cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D, cube ? blackCube : black->name);
                continue;
            }
            const GLenum target = cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
            bindTexture(i, target, t->name);
            const render::Sampler& sm = s.samplers[i];
            if (memcmp(&sm, &t->applied, sizeof(sm)) == 0)
                continue;
            const bool pow2 = es3 || (powerOfTwo(t->desc.width) && powerOfTwo(t->desc.height));
            const auto wrap = [pow2, cube](uint8_t a) -> GLint {
                return cube || !pow2 || a == render::AddressClamp ? GL_CLAMP_TO_EDGE
                     : a == render::AddressMirror ? GL_MIRRORED_REPEAT : GL_REPEAT;
            };
            const bool mips = t->desc.levels > 1 && sm.mip != render::MipNone && (es3 || t->mipComplete) && pow2;
            const bool linear = (sm.filter & 1) != 0;
            const GLint minFilter = !mips ? (linear ? GL_LINEAR : GL_NEAREST)
                                  : sm.mip == render::MipLinear ? (linear ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR)
                                                                : (linear ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST);
            ++cx().stats.samplerSets;
            gl.TexParameteri(target, GL_TEXTURE_WRAP_S, wrap(sm.addressU));
            gl.TexParameteri(target, GL_TEXTURE_WRAP_T, wrap(sm.addressV));
            gl.TexParameteri(target, GL_TEXTURE_MIN_FILTER, minFilter);
            gl.TexParameteri(target, GL_TEXTURE_MAG_FILTER, (sm.filter & 2) ? GL_LINEAR : GL_NEAREST);
            t->applied = sm;
        }
    }

    // Blending (BOTHSRCALPHA and BOTHINVSRCALPHA as their pairs), colour mask, depth, culling.
    const uint64_t rasterBits = uint64_t(s.blendEnable != 0)
        | (uint64_t(s.srcBlend) << 8) | (uint64_t(s.dstBlend) << 16)
        | (uint64_t(s.colorMask & 0xf) << 24)
        | (uint64_t(s.depthEnable != 0) << 32) | (uint64_t(s.depthEnable && s.depthWrite) << 33)
        | (uint64_t(s.depthFunc) << 40) | (uint64_t(s.cullMode) << 48);
    if (!fastDraw || rasterBits != cx().lastRasterBits)
    {
        uint8_t src = s.srcBlend, dst = s.dstBlend;
        if (src == 12 || src == 13)
        {
            dst = src == 12 ? 6 : 5;
            src = src == 12 ? 5 : 6;
        }
        const GLenum colorSrc = blendFactor(src), colorDst = blendFactor(dst);
        setBlend(s.blendEnable != 0, colorSrc, colorDst, alphaFactor(colorSrc), alphaFactor(colorDst));
        setColorMask(s.colorMask & 0xf);
        const GLenum func = s.depthFunc >= 1 && s.depthFunc <= 8 ? GL_NEVER + (s.depthFunc - 1u) : GL_ALWAYS;
        setDepth(s.depthEnable != 0, s.depthEnable && s.depthWrite, func);
        setCull(s.cullMode);
        cx().lastRasterBits = rasterBits;
    }

    // Vertex inputs: the layout's elements for the usages the program reads, (0, 0, 0, 1) for missing ones.
    const render::VertexLayout& layout = render::layout(s.layout);
    if (staticRef && staticRef->vb && !bakedBuffer && !clipPositions)
    {
        uint32_t arrays;
        if (p->lastLayout == s.layout)
        {
            arrays = p->lastLayoutArrays;
        }
        else
        {
            arrays = 0;
            for (uint32_t i = 0; i < layout.count; ++i)
            {
                const render::VertexElement& e = layout.elements[i];
                if (e.usage < render::UsageCount && (p->attributes & (1u << e.usage)))
                    arrays |= 1u << e.usage;
            }
            p->lastLayout = s.layout;
            p->lastLayoutArrays = uint16_t(arrays);
        }
        const uint32_t missing = (p->attributes & ~arrays) & ~cx().genericSet;
        if (missing)
        {
            for (uint32_t u = 0; missing >> u; ++u)
                if (missing & (1u << u))
                {
                    gl.VertexAttrib4f(u, 0.0f, 0.0f, 0.0f, 1.0f);
                    cx().genericSet |= 1u << u;
                }
        }
        const GLuint vao = vaoFor(staticRef->vb, staticRef->ib, s.layout, arrays);
        if (vao)
        {
            bindVao(vao);
            const uint64_t start = statsOn ? ticksUs() : 0;
            if (staticRef->ib)
                gl.DrawElementsBaseVertex(primitiveMode(s.primitive), GLsizei(d.count), GL_UNSIGNED_SHORT,
                                          reinterpret_cast<const void*>(uintptr_t(staticRef->ibOff)),
                                          GLint(staticRef->vbOff / layout.stride));
            else
                gl.DrawArrays(primitiveMode(s.primitive), GLint(staticRef->vbOff / layout.stride), GLsizei(d.count));
            if (statsOn)
                cx().stats.drawCallUs += ticksUs() - start;
            ++cx().stats.draws;
            return;
        }
    }
    bindVao(0);
    // In a GL buffer the pointers are offsets in it (gles_vbo), else client memory.
    uintptr_t vertexOffset = 0;
    const GLuint vertexBuffer = bakedBuffer ? bakedBuffer : vbo ? bufferOf(d.vertices, &vertexOffset) : 0;
    bindArray(vertexBuffer);
    const uint8_t* base = vertexBuffer ? reinterpret_cast<const uint8_t*>(vertexOffset)
                                       : static_cast<const uint8_t*>(d.vertices);
    uint32_t arrays = 0;
    for (uint32_t i = 0; i < layout.count; ++i)
    {
        const render::VertexElement& e = layout.elements[i];
        if (e.usage >= render::UsageCount || !(p->attributes & (1u << e.usage)))
            continue;
        GLint size;
        GLenum type;
        GLboolean normalized;
        attributeFormat(e.type, &size, &type, &normalized);
        Input& in = cx().inputs[e.usage];
        const void* pointer = base + e.offset;
        GLsizei stride = layout.stride;
        if (clipPositions && e.usage == render::UsagePosition)
        {
            pointer = clipPositions;
            size = 4;
            type = GL_FLOAT;
            normalized = GL_FALSE;
            stride = 16;
        }
        if (in.pointer != pointer || in.buffer != vertexBuffer || in.size != size || in.type != type
            || in.normalized != normalized || in.stride != stride)
        {
            gl.VertexAttribPointer(e.usage, size, type, normalized, stride, pointer);
            in = Input{ pointer, vertexBuffer, size, type, normalized, stride };
            ++cx().stats.pointerCalls;
        }
        else
        {
            ++cx().stats.pointerSkips;
        }
        arrays |= 1u << e.usage;
    }
    const uint32_t missing = p->attributes & ~arrays;
    setArrays(arrays);
    for (uint32_t u = 0; (missing & ~cx().genericSet) >> u; ++u)
        if ((missing & ~cx().genericSet) & (1u << u))
        {
            gl.VertexAttrib4f(u, 0.0f, 0.0f, 0.0f, 1.0f);
            cx().genericSet |= 1u << u;
        }

    if (d.indices)
    {
        uintptr_t indexOffset = 0;
        const GLuint indexBuffer = vbo ? bufferOf(d.indices, &indexOffset) : 0;
        bindElement(indexBuffer);
        const uint64_t start = statsOn ? ticksUs() : 0;
        gl.DrawElements(primitiveMode(s.primitive), GLsizei(d.count), GL_UNSIGNED_SHORT,
                        indexBuffer ? reinterpret_cast<const void*>(indexOffset) : d.indices);
        if (statsOn)
            cx().stats.drawCallUs += ticksUs() - start;
    }
    else
    {
        const uint64_t start = statsOn ? ticksUs() : 0;
        gl.DrawArrays(primitiveMode(s.primitive), 0, GLsizei(d.count));
        if (statsOn)
            cx().stats.drawCallUs += ticksUs() - start;
    }
    ++cx().stats.draws;
}

void Device::Impl::drawFrame(render::Frame& frame)
{
    collectGarbage();
    uploadFrameData(frame, frame.index % Slots);
    if (worldBatch)
    {
        dropFreedBakes();
        if (bakeBytes + (8ull << 20) > bakeBudget)
            resetBakes();
        sealChunks(frame.index);
    }
    drawScenes(frame, 0, frame.sceneCount);
}

// timing_log: how many of a scene's draws could join the draw before them (Stats::merge*). Measures only.
void Device::Impl::countMerges(const render::Frame& frame, const render::Scene& scene)
{
    Stats& st = cx().stats;
    const render::DrawCall* prev = nullptr;
    bool inRun = false;
    const auto constantsEqual = [&frame](uint32_t a, uint32_t b, uint32_t floats) {
        if (a == render::NoConstants || b == render::NoConstants)
            return a == b;
        return a == b || memcmp(frame.constants + a, frame.constants + b, floats * sizeof(float)) == 0;
    };
    for (uint32_t n = 0; n < scene.drawCount; ++n)
    {
        const render::DrawCall& d = frame.draws[scene.firstDraw + n];
        if (!d.count)
            continue;
        {
            const uintptr_t at = uintptr_t(d.vertices);
            uint32_t kind = 0;
            if (!(at >= uintptr_t(frame.vertices) && at < uintptr_t(frame.vertices) + frame.vertexCapacity))
            {
                LwLockGuard guard(buffersLock);
                auto it = buffers.upper_bound(at);
                kind = 2;
                if (it != buffers.begin())
                {
                    --it;
                    if (at < it->first + it->second->size)
                        kind = it->second->writes.load(std::memory_order_relaxed) <= 1 ? 1 : 2;
                }
            }
            const uint8_t vp = d.state.vertexProgram < render::VpCount ? d.state.vertexProgram : 0;
            ++st.sourceDraws[vp][kind];
            st.sourceTriangles[vp] += d.state.primitive == render::PrimitiveTriangles ? d.count / 3
                                    : d.count > 2 ? d.count - 2 : 0;
        }
        ++st.mergeSeen;
        bool joined = false;
        if (prev)
        {
            const render::DrawState& a = prev->state;
            const render::DrawState& b = d.state;
            const bool sameState = memcmp(&a, &b, offsetof(render::DrawState, pad)) == 0;
            if (!sameState)
                ++st.mergeState;
            else if (prev->viewport != d.viewport)
                ++st.mergeViewport;
            else if (!constantsEqual(prev->vertexConstants, d.vertexConstants,
                                     render::vertexProgram(render::VertexProgram(b.vertexProgram)).constantFloats))
                ++st.mergeVertexConstants;
            else if (!constantsEqual(prev->fragmentConstants, d.fragmentConstants,
                                     render::fragmentProgram(render::FragmentProgram(b.fragmentProgram)).constantFloats))
                ++st.mergeFragmentConstants;
            else if (b.primitive != render::PrimitiveTriangles)
                ++st.mergeStrips;
            else
            {
                joined = true;
                if (prev->vertices == d.vertices && prev->indices && d.indices)
                    ++st.mergeSameVertices;
                else
                {
                    ++st.mergeCopy;
                    const uint32_t vertices = d.indices ? d.vertexCount : d.count;
                    st.mergeCopyBytes += uint64_t(vertices) * render::layout(b.layout).stride;
                }
            }
        }
        if (joined && !inRun)
            ++st.mergeRuns;
        inRun = joined;
        prev = &d;
    }

    // Static world materials of the scene.
    {
        std::vector<uint64_t> opaque, blended, classes;
        for (uint32_t n = 0; n < scene.drawCount; ++n)
        {
            const render::DrawCall& d = frame.draws[scene.firstDraw + n];
            const uint8_t vp = d.state.vertexProgram;
            if (!d.count || !(vp == render::VpWorld || vp == render::VpWorldHeadlight || vp == render::VpWorldReflect
                              || vp == render::VpWorldHeadlightReflect))
                continue;
            const uintptr_t at = uintptr_t(d.vertices);
            if (at >= uintptr_t(frame.vertices) && at < uintptr_t(frame.vertices) + frame.vertexCapacity)
                continue;
            uint64_t key = 1469598103934665603ull;
            const auto mix = [&key](const void* p, size_t bytes) {
                const uint8_t* b = static_cast<const uint8_t*>(p);
                for (size_t i = 0; i < bytes; ++i)
                    key = (key ^ b[i]) * 1099511628211ull;
            };
            uint64_t classKey = 0;
            {
                render::DrawState state = d.state;
                for (uint32_t u = 0; u < render::MaxSamplers; ++u)
                {
                    const render::TextureStorage* t = state.textures[u];
                    if (t && !t->desc.target)
                    {
                        const uint64_t c = uint64_t(t->desc.format) | uint64_t(t->desc.levels) << 8
                                         | uint64_t(t->desc.width) << 16 | uint64_t(t->desc.height) << 32
                                         | uint64_t(t->desc.cube) << 48;
                        if (!d.state.blendEnable)
                            ++st.textureClasses[c];
                        state.textures[u] = reinterpret_cast<const render::TextureStorage*>(uintptr_t(c * 2654435761u));
                    }
                }
                uint64_t k = 1469598103934665603ull;
                const uint8_t* b = reinterpret_cast<const uint8_t*>(&state);
                for (size_t i = 0; i < offsetof(render::DrawState, pad); ++i)
                    k = (k ^ b[i]) * 1099511628211ull;
                const uint8_t* v = reinterpret_cast<const uint8_t*>(&d.viewport);
                for (size_t i = 0; i < sizeof(d.viewport); ++i)
                    k = (k ^ v[i]) * 1099511628211ull;
                classKey = k;
            }
            mix(&d.state, offsetof(render::DrawState, pad));
            mix(&d.viewport, sizeof(d.viewport));
            if (d.fragmentConstants != render::NoConstants)
            {
                const size_t bytes =
                    render::fragmentProgram(render::FragmentProgram(d.state.fragmentProgram)).constantFloats * 4;
                mix(frame.constants + d.fragmentConstants, bytes);
                const uint8_t* f = reinterpret_cast<const uint8_t*>(frame.constants + d.fragmentConstants);
                for (size_t i = 0; i < bytes; ++i)
                    classKey = (classKey ^ f[i]) * 1099511628211ull;
            }
            ++st.worldStatic;
            if (d.state.blendEnable)
            {
                ++st.worldBlended;
                blended.push_back(key);
            }
            else
            {
                opaque.push_back(key);
                classes.push_back(classKey);
            }
        }
        // Class keys: the fragment constants stay part of the material.
        std::sort(classes.begin(), classes.end());
        st.worldOpaqueClassKeys += uint32_t(std::unique(classes.begin(), classes.end()) - classes.begin());
        for (std::vector<uint64_t>* v : { &opaque, &blended })
        {
            std::sort(v->begin(), v->end());
            const uint32_t keys = uint32_t(std::unique(v->begin(), v->end()) - v->begin());
            (v == &opaque ? st.worldOpaqueKeys : st.worldBlendedKeys) += keys;
        }
    }

    // Batching runs: as above, with the vertex constants free to differ.
    const auto closeRun = [&st, &frame](const render::DrawCall* first, uint32_t length, const render::Scene& sc,
                                        uint32_t start) {
        if (length < 2)
            return;
        const uint32_t bucket = length < 4 ? 0 : length < 8 ? 1 : length < 16 ? 2 : length < 32 ? 3 : 4;
        ++st.batchRuns[bucket];
        st.batchDraws += length;
        st.batchProgramDraws[first->state.vertexProgram] += length;
        const uint32_t stride = render::layout(first->state.layout).stride;
        for (uint32_t n = start, seen = 0; n < sc.drawCount && seen < length; ++n)
        {
            const render::DrawCall& d = frame.draws[sc.firstDraw + n];
            if (!d.count)
                continue;
            ++seen;
            st.batchVertexBytes += uint64_t(d.indices ? d.vertexCount : d.count) * stride;
            st.batchIndices += d.indices ? d.count : 0;
        }
    };
    const render::DrawCall* first = nullptr;
    prev = nullptr;
    uint32_t length = 0, start = 0;
    for (uint32_t n = 0; n < scene.drawCount; ++n)
    {
        const render::DrawCall& d = frame.draws[scene.firstDraw + n];
        if (!d.count)
            continue;
        bool together = false;
        if (prev && d.state.primitive == render::PrimitiveTriangles)
        {
            const render::DrawState& a = prev->state;
            const render::DrawState& b = d.state;
            together = memcmp(&a, &b, offsetof(render::DrawState, pad)) == 0 && prev->viewport == d.viewport
                    && constantsEqual(prev->fragmentConstants, d.fragmentConstants,
                                      render::fragmentProgram(render::FragmentProgram(b.fragmentProgram)).constantFloats)
                    && (prev->vertexConstants == render::NoConstants) == (d.vertexConstants == render::NoConstants);
        }
        if (together)
        {
            ++length;
            const uint8_t vp = d.state.vertexProgram;
            ++st.batchProgramPairs[vp];
            const render::VertexProgramInfo& info = render::vertexProgram(render::VertexProgram(vp));
            if (d.vertexConstants != render::NoConstants)
                for (uint32_t f = 0; f < info.fieldCount && f < 16; ++f)
                {
                    const render::UniformField& field = info.fields[f];
                    if (memcmp(frame.constants + prev->vertexConstants + field.offset,
                               frame.constants + d.vertexConstants + field.offset, field.count * sizeof(float)) != 0)
                        ++st.batchFieldDiffs[vp][f];
                }
        }
        else
        {
            closeRun(first, length, scene, start);
            first = d.state.primitive == render::PrimitiveTriangles ? &d : nullptr;
            length = first ? 1 : 0;
            start = n;
        }
        prev = d.state.primitive == render::PrimitiveTriangles ? &d : nullptr;
    }
    closeRun(first, length, scene, start);
}

// ---- gles_split ----------------------------------------------------------------------------------------------------

// A context's model of the GL state, forgotten: every first use issues its call.
void Device::Impl::forgetState(Ctx& c)
{
    c.state = State();
    for (uint32_t u = 0; u < render::MaxSamplers; ++u)
    {
        c.state.textures[u] = ~0u;
        c.state.targets[u] = 0;
        c.splitTextures[u] = reinterpret_cast<const Texture*>(~uintptr_t(0));
        c.splitSamplers[u] = ~1u;
        c.samplers[u] = ~0u;
        c.lastBoundTex[u] = nullptr;
        c.lastBoundSam[u] = ~0u;
    }
    c.state.activeUnit = ~0u;
    c.state.arrays = 0;             // the replay starts with every array disabled
    c.boundVao = ~0u;
    c.boundArray = c.boundElement = ~0u;
    for (Input& in : c.inputs)
        in = Input{};
    c.genericSet = 0;
    c.splitProgram = nullptr;
    c.lastProgramKey = ~0u;
    c.lastProgram = nullptr;
    c.lastRasterBits = ~0ull;
    c.lastDrawViewport = 0xffff;
}

int Device::Impl::splitEntry(void* self)
{
    if (perf::enabled())
        perf::trackThread("gles_plan");
    static_cast<Impl*>(self)->splitRun();
    return 0;
}

// The planner: per frame, the draw path with the recording GL.
void Device::Impl::splitRun()
{
    current = &auxCtx;
    t_gl = &splitGl;
    t_split = &splitStream;
    while (true)
    {
        render::Frame* frame = nullptr;
        render::Frame* resolveOnly = nullptr;
        {
            LockGuard guard(splitMutex);
            while (running && !splitFrame && splitResolveQueue.empty())
                splitStart.wait();
            if (!running)
                break;
            if (splitFrame)
            {
                frame = splitFrame;
                splitFrame = nullptr;
                splitPlanPending.store(false, std::memory_order_relaxed);
            }
            else
            {
                resolveOnly = splitResolveQueue.front();
                splitResolveQueue.erase(splitResolveQueue.begin());
            }
        }
        const auto resolve = [this](render::Frame* f) {
            if (!f->resolve)
                return;
            const uint64_t start = ticksUs();
            f->resolve(*f);
            f->resolve = nullptr;
            splitResolveUs.fetch_add(ticksUs() - start, std::memory_order_relaxed);
        };
        if (resolveOnly)
        {
            resolve(resolveOnly);
            predecode(*resolveOnly);
            continue;
        }
        // The frames submitted up to this one, resolved in order first (usually done already).
        while (true)
        {
            render::Frame* next = nullptr;
            {
                LockGuard guard(splitMutex);
                if (!splitResolveQueue.empty() && splitResolveQueue.front()->index <= frame->index)
                {
                    next = splitResolveQueue.front();
                    splitResolveQueue.erase(splitResolveQueue.begin());
                }
            }
            if (!next)
                break;
            resolve(next);
            predecode(*next);
        }
        if (frame->resolve)
        {
            resolve(frame);
            predecode(*frame);
        }
        const uint64_t start = ticksUs();
        planScenes(*frame);
        splitPlanUs.fetch_add(ticksUs() - start, std::memory_order_relaxed);
    }
}

// The decoded levels of a texture for the frame in this slot (helper), within the slot's budget; null past it (the
// render thread then decodes).
Device::Impl::Staged* Device::Impl::stageTexture(Texture* t, uint32_t slot)
{
    const size_t Budget = 24u << 20;
    if (splitStagedBytes[slot] > Budget || t->desc.target || t->source.empty())
        return nullptr;
    const uint64_t start = ticksUs();
    std::unique_ptr<Staged> st(new Staged());
    st->t = t;
    st->writes = t->writes.load(std::memory_order_acquire);
    uploadFormat(t, &st->format, &st->type);
    decodeTexture(t, st->type, st->data, st->offsets);
    splitStagedBytes[slot] += st->data.size();
    Staged* raw = st.get();
    splitStaged[slot].push_back(std::move(st));
    splitStagedOf[slot][t] = raw;
    splitDecodeUs.fetch_add(ticksUs() - start, std::memory_order_relaxed);
    splitDecodes.fetch_add(1, std::memory_order_relaxed);
    return raw;
}

// After a frame's resolve (helper, usually while the render thread still draws the frame before): the uploads its
// draws will need, decoded. The slot's previous frame is complete (beginFrame waited for it): its staging goes.
void Device::Impl::predecode(render::Frame& frame)
{
    const uint32_t slot = frame.index % Slots;
    splitStaged[slot].clear();
    splitStagedOf[slot].clear();
    splitStagedBytes[slot] = 0;
    for (uint32_t i = 0; i < frame.drawCount; ++i)
    {
        const render::DrawCall& d = frame.draws[i];
        if (!d.count)
            continue;
        for (const render::TextureStorage* storage : d.state.textures)
        {
            Texture* t = const_cast<Texture*>(static_cast<const Texture*>(storage));
            const uint32_t writes = t ? t->writes.load(std::memory_order_acquire) : 0;
            if (!t || t->desc.target || writes == t->uploaded || splitStagedOf[slot].count(t))
                continue;
            // Decoded already for a frame before (same writes): that frame's upload serves this one too.
            bool decoded = false;
            for (uint32_t other = 0; other < Slots && !decoded; ++other)
            {
                if (other == slot)
                    continue;
                auto found = splitStagedOf[other].find(t);
                decoded = found != splitStagedOf[other].end() && found->second->writes == writes;
            }
            if (decoded)
                continue;
            if (splitPlanPending.load(std::memory_order_relaxed) || !stageTexture(t, slot))
                return;
        }
    }
}

// Publishes the plan so far, and wakes the render thread when it waits for it.
static inline void commitSplit(SplitStream& stream, std::atomic<bool>& waiting, Mutex& mutex, CondVar& progress)
{
    stream.committed.store(stream.written(), std::memory_order_seq_cst);
    if (waiting.load(std::memory_order_seq_cst))
    {
        LockGuard guard(mutex);
        progress.signal();
    }
}

// Stable-sort maximal contiguous opaque depth-writing runs within a scene by state/buffers/texture
// to cut program/VAO/texture switching while preserving exact depth and alpha-blended order.
void Device::Impl::sortSceneOpaque(const render::Frame& frame, const render::Scene& scene, bool depth,
                                   std::vector<uint32_t>& order, std::vector<SortItem>& items,
                                   const Slot::StaticRef* staticRefs)
{
    if (!sortOpaque || !depth || order.size() < 4)
        return;
    const uintptr_t arenaBase = uintptr_t(frame.vertices);
    const uintptr_t arenaEnd = arenaBase + frame.vertexCapacity;
    const auto inArena = [arenaBase, arenaEnd](const void* p) {
        const uintptr_t at = uintptr_t(p);
        return at >= arenaBase && at < arenaEnd;
    };
    const uint32_t total = uint32_t(order.size());
    uint32_t k = 0;
    while (k < total)
    {
        const render::DrawCall& dk = frame.draws[scene.firstDraw + order[k]];
        if (dk.state.blendEnable || !dk.state.depthEnable || !dk.state.depthWrite)
        {
            ++k;
            continue;
        }
        uint32_t rEnd = k + 1;
        while (rEnd < total)
        {
            const render::DrawCall& dr = frame.draws[scene.firstDraw + order[rEnd]];
            if (dr.state.blendEnable || !dr.state.depthEnable || !dr.state.depthWrite)
                break;
            ++rEnd;
        }
        if (rEnd - k >= 2)
        {
            const uint32_t runCount = rEnd - k;
            items.resize(runCount);
            const auto fillItem = [&](uint32_t r, const void* vbPtr, const void* ibPtr, uint32_t ibOff) {
                const uint32_t idx = order[k + r];
                const render::DrawCall& dr = frame.draws[scene.firstDraw + idx];
                const render::DrawState& s = dr.state;
                const uint32_t prog = uint32_t(s.vertexProgram) | uint32_t(s.fragmentProgram) << 8 | variant(s) << 16;
                SortItem& item = items[r];
                item.idx = idx;
                item.ibOff = ibOff;
                item.key1 = (uint64_t(prog) << 40) | (uint64_t(s.layout) << 32)
                          | (uint64_t(s.cullMode) << 24) | (uint64_t(s.depthFunc) << 16)
                          | uint64_t(dr.viewport);
                item.key2 = uint64_t(uintptr_t(s.textures[0]));
                item.vb = vbPtr;
                item.ib = ibPtr;
            };
            if (staticRefs)
            {
                for (uint32_t r = 0; r < runCount; ++r)
                {
                    const Slot::StaticRef& sr = staticRefs[scene.firstDraw + order[k + r]];
                    fillItem(r, sr.vb, sr.ib, sr.ibOff);
                }
            }
            else
            {
                LwLockGuard guard(buffersLock);
                const auto findBuf = [this](const void* pointer) -> const void* {
                    const uintptr_t at = uintptr_t(pointer);
                    auto it = buffers.upper_bound(at);
                    if (it == buffers.begin())
                        return nullptr;
                    --it;
                    const Buffer* b = it->second;
                    return (at < it->first + b->size && b->writes.load(std::memory_order_relaxed) <= 1) ? b : nullptr;
                };
                for (uint32_t r = 0; r < runCount; ++r)
                {
                    const render::DrawCall& dr = frame.draws[scene.firstDraw + order[k + r]];
                    fillItem(r, inArena(dr.vertices) ? nullptr : findBuf(dr.vertices),
                             (dr.indices && !inArena(dr.indices)) ? findBuf(dr.indices) : nullptr, 0);
                }
            }
            std::stable_sort(items.begin(), items.end(),
                             [&frame, &scene](const SortItem& a, const SortItem& b) {
                if (a.key1 != b.key1) return a.key1 < b.key1;
                if (a.vb != b.vb) return a.vb < b.vb;
                if (a.ib != b.ib) return a.ib < b.ib;
                if (a.key2 != b.key2) return a.key2 < b.key2;
                const render::DrawCall& da = frame.draws[scene.firstDraw + a.idx];
                const render::DrawCall& db = frame.draws[scene.firstDraw + b.idx];
                if (da.state.textures[1] != db.state.textures[1])
                    return da.state.textures[1] < db.state.textures[1];
                if (da.vertexConstants != db.vertexConstants)
                    return da.vertexConstants < db.vertexConstants;
                if (da.fragmentConstants != db.fragmentConstants)
                    return da.fragmentConstants < db.fragmentConstants;
                return a.ibOff < b.ibOff;
            });
            for (uint32_t r = 0; r < runCount; ++r)
                order[k + r] = items[r].idx;
            if (statsOn && split)
                ++splitStats.sortedOpaqueRuns;
        }
        k = rEnd;
    }
}

// Merge consecutive non-indexed arena draws (e.g. 2D HUD/font quads, strips, fans) with identical state,
// viewport, and shader constants into a single GL_TRIANGLES draw; returns merged draw count (0 if < 2).
uint32_t Device::Impl::mergeSceneBatch2d(const render::Frame& frame, const render::Scene& scene,
                                         const std::vector<uint32_t>& order, uint32_t startIdx,
                                         std::vector<uint8_t>& verts, size_t& used, render::DrawCall* mergedOut)
{
    if (!batch2d)
        return 0;
    const render::DrawCall& d = frame.draws[scene.firstDraw + order[startIdx]];
    const uintptr_t arenaBase = uintptr_t(frame.vertices);
    const uintptr_t arenaEnd = arenaBase + frame.vertexCapacity;
    const auto inArena = [arenaBase, arenaEnd](const void* p) {
        const uintptr_t at = uintptr_t(p);
        return at >= arenaBase && at < arenaEnd;
    };
    if (d.indices || d.count < 3 || !inArena(d.vertices)
        || d.state.vertexProgram >= render::VpCount || d.state.fragmentProgram >= render::FpCount)
        return 0;
    const auto triVerts = [](uint8_t prim, uint32_t c) -> uint32_t {
        if (prim == render::PrimitiveTriangles)
            return (c / 3) * 3;
        return c >= 3 ? (c - 2) * 3 : 0;
    };
    const uint32_t stride = render::layout(d.state.layout).stride;
    const uint32_t v0 = triVerts(d.state.primitive, d.count);
    if (!stride || !v0 || used + size_t(v0) * stride > SplitBatchCap)
        return 0;
    const auto sameBatchState = [](const render::DrawState& a, const render::DrawState& b) -> bool {
        return memcmp(a.textures, b.textures, sizeof(a.textures)) == 0
            && memcmp(a.samplers, b.samplers, sizeof(a.samplers)) == 0
            && a.vertexProgram == b.vertexProgram && a.fragmentProgram == b.fragmentProgram
            && a.layout == b.layout && a.blendEnable == b.blendEnable
            && a.srcBlend == b.srcBlend && a.dstBlend == b.dstBlend
            && a.colorMask == b.colorMask && a.alphaTest == b.alphaTest
            && a.depthEnable == b.depthEnable && a.depthWrite == b.depthWrite
            && a.depthFunc == b.depthFunc && a.cullMode == b.cullMode
            && a.factorOutput == b.factorOutput;
    };
    const auto sameConsts = [&frame](uint32_t a, uint32_t b, uint32_t floats) -> bool {
        if (a == b)
            return true;
        if (a == render::NoConstants || b == render::NoConstants)
            return false;
        return memcmp(frame.constants + a, frame.constants + b, floats * sizeof(float)) == 0;
    };
    const uint32_t vFloats = render::vertexProgram(render::VertexProgram(d.state.vertexProgram)).constantFloats;
    const uint32_t fFloats = render::fragmentProgram(render::FragmentProgram(d.state.fragmentProgram)).constantFloats;
    const uint32_t count = uint32_t(order.size());
    uint32_t totalVerts = v0;
    uint32_t m = startIdx + 1;
    while (m < count)
    {
        const render::DrawCall& d2 = frame.draws[scene.firstDraw + order[m]];
        if (d2.indices || d2.count < 3 || !inArena(d2.vertices) || d2.viewport != d.viewport
            || !sameBatchState(d.state, d2.state)
            || !sameConsts(d.vertexConstants, d2.vertexConstants, vFloats)
            || !sameConsts(d.fragmentConstants, d2.fragmentConstants, fFloats))
            break;
        const uint32_t addVerts = triVerts(d2.state.primitive, d2.count);
        if (!addVerts || used + size_t(totalVerts + addVerts) * stride > SplitBatchCap)
            break;
        totalVerts += addVerts;
        ++m;
    }
    if (m - startIdx < 2)
        return 0;
    if (verts.size() < SplitBatchCap)
        verts.resize(SplitBatchCap);
    uint8_t* dst = verts.data() + used;
    uint8_t* out = dst;
    for (uint32_t j = startIdx; j < m; ++j)
    {
        const render::DrawCall& dj = frame.draws[scene.firstDraw + order[j]];
        const uint8_t* src = static_cast<const uint8_t*>(dj.vertices);
        if (dj.state.primitive == render::PrimitiveTriangles)
        {
            const uint32_t nv = (dj.count / 3) * 3;
            memcpy(out, src, size_t(nv) * stride);
            out += size_t(nv) * stride;
        }
        else if (dj.state.primitive == render::PrimitiveStrip)
        {
            for (uint32_t t = 0; t + 2 < dj.count; ++t)
            {
                const uint32_t i0 = (t & 1) ? t + 1 : t;
                const uint32_t i1 = (t & 1) ? t : t + 1;
                memcpy(out, src + size_t(i0) * stride, stride); out += stride;
                memcpy(out, src + size_t(i1) * stride, stride); out += stride;
                memcpy(out, src + size_t(t + 2) * stride, stride); out += stride;
            }
        }
        else
        {
            for (uint32_t t = 1; t + 1 < dj.count; ++t)
            {
                memcpy(out, src, stride); out += stride;
                memcpy(out, src + size_t(t) * stride, stride); out += stride;
                memcpy(out, src + size_t(t + 1) * stride, stride); out += stride;
            }
        }
    }
    used += size_t(totalVerts) * stride;
    *mergedOut = d;
    mergedOut->state.primitive = render::PrimitiveTriangles;
    mergedOut->vertices = dst;
    mergedOut->count = totalVerts;
    mergedOut->vertexCount = totalVerts;
    mergedOut->indices = nullptr;
    return m - startIdx;
}

// drawScenes, planned: the same targets, clears, draws and discards.
void Device::Impl::planScenes(render::Frame& frame)
{
    forgetState(cx());
    cx().drawIndex = frame.index;
    splitBatchUsed = 0;
    Slot& slot = slots[frame.index % Slots];
    for (uint32_t i = 0; i < frame.sceneCount; ++i)
    {
        const render::Scene& scene = frame.scenes[i];
        Texture* color = scene.target.color ? const_cast<Texture*>(static_cast<const Texture*>(scene.target.color))
                                            : slot.offscreen;
        if (!color)
            continue;
        bool depthUsed = scene.target.depth && scene.depthCleared;
        for (uint32_t n = 0; n < scene.drawCount && scene.target.depth && !depthUsed; ++n)
            depthUsed = frame.draws[scene.firstDraw + n].state.depthEnable != 0;
        Depth* depth = depthUsed ? const_cast<Depth*>(static_cast<const Depth*>(scene.target.depth)) : nullptr;
        const uint32_t face = scene.target.face < 6 ? scene.target.face : 0;
        {
            uint32_t* o = t_split->reserve(5 + 2 * PointerWords);
            o[0] = SpTarget;
            putPointer(o + 1, color);
            putPointer(o + 1 + PointerWords, depth);
            o[1 + 2 * PointerWords] = face;
            o[2 + 2 * PointerWords] = scene.width;
            o[3 + 2 * PointerWords] = scene.height;
            o[4 + 2 * PointerWords] = !scene.target.color ? 1u : 0u;
            // Making a target can bind textures: their state is unknown after it.
            color->splitFrame = frame.index;
            cx().state.activeUnit = ~0u;
            cx().splitTextures[0] = reinterpret_cast<const Texture*>(~uintptr_t(0));
        }
        if (depth && scene.depthCleared)
        {
            setDepth(cx().state.depthTest == 1, true, cx().state.depthFunc ? cx().state.depthFunc : GL_LESS);
            gl.ClearDepthf(scene.clearDepth);
            gl.Clear(GL_DEPTH_BUFFER_BIT);
        }
        splitOrder.clear();
        splitOrder.reserve(scene.drawCount);
        for (uint32_t n = 0; n < scene.drawCount; ++n)
            if (frame.draws[scene.firstDraw + n].count)
                splitOrder.push_back(n);
        sortSceneOpaque(frame, scene, depth != nullptr, splitOrder, splitSortItems, nullptr);
        uint32_t emitted = 0;
        const uint32_t count = uint32_t(splitOrder.size());
        for (uint32_t k = 0; k < count; ++k)
        {
            const render::DrawCall& d = frame.draws[scene.firstDraw + splitOrder[k]];
            render::DrawCall merged;
            const uint32_t mergedCount = (batch2d && !d.indices)
                                       ? mergeSceneBatch2d(frame, scene, splitOrder, k, splitBatchVerts,
                                                           splitBatchUsed, &merged)
                                       : 0;
            if (mergedCount >= 2)
            {
                planDraw(frame, merged);
                if (statsOn)
                    splitStats.batched2dRemoved += (mergedCount - 1);
                k += mergedCount - 1;
            }
            else
            {
                planDraw(frame, d);
            }
            if ((emitted++ & 7) == 7 || splitWaiting.load(std::memory_order_relaxed))
                commitSplit(splitStream, splitWaiting, splitMutex, splitProgress);
        }
        if (depth && gl.DiscardFramebufferEXT)
        {
            bool later = false;
            for (uint32_t k = i + 1; k < frame.sceneCount && !later; ++k)
                later = frame.scenes[k].target.depth == scene.target.depth && !frame.scenes[k].depthCleared;
            if (!later)
            {
                const GLenum attachment = GL_DEPTH_ATTACHMENT;
                gl.DiscardFramebufferEXT(GL_FRAMEBUFFER, 1, &attachment);
            }
        }
    }
    t_split->reserve(1)[0] = SpEnd;
    commitSplit(splitStream, splitWaiting, splitMutex, splitProgress);
}

// draw(), planned (no uniform buffers, no vertex buffers, sampler objects): the same checks and calls, with the
// program, its constants, textures, samplers and uploads as operations the render thread resolves.
void Device::Impl::planDraw(const render::Frame& frame, const render::DrawCall& d)
{
    const render::DrawState& s = d.state;
    const uint32_t v = variant(s);
    const uint32_t key = uint32_t(s.vertexProgram) | uint32_t(s.fragmentProgram) << 8 | v << 16;
    Program* p;
    {
        auto it = cx().programs.find(key);
        if (it == cx().programs.end())
        {
            it = cx().programs.emplace(key, Program()).first;
            it->second.splitVertex = s.vertexProgram;
            it->second.splitFragment = s.fragmentProgram;
            it->second.splitVariant = v;
        }
        p = &it->second;
    }
    if (s.vertexProgram >= render::VpCount)
        return;
    if (cx().splitProgram != p)
    {
        uint32_t* o = t_split->reserve(1 + PointerWords);
        o[0] = SpProgram;
        putPointer(o + 1, p);
        cx().splitProgram = p;
        ++cx().stats.programs;
    }
    if (p->frame != cx().drawIndex)
    {
        p->frame = cx().drawIndex;
        p->vertexConstants = p->fragmentConstants = ~0u;
        p->viewport = 0xffff;
    }

    const render::VertexProgramInfo& vinfo = render::vertexProgram(render::VertexProgram(s.vertexProgram));
    const render::FragmentProgramInfo& finfo = render::fragmentProgram(render::FragmentProgram(s.fragmentProgram));
    const auto constants = [&](uint32_t kind, uint32_t offset, const render::UniformField* fields, uint32_t count,
                               uint32_t maxFields, std::vector<float>& values, uint32_t floats) {
        const float* c = frame.constants + offset;
        if (values.size() < floats)
            values.assign(floats, NAN);
        for (uint32_t i = 0; i < count && i < maxFields; ++i)
        {
            const render::UniformField& f = fields[i];
            float* shadow = &values[f.offset];
            if (memcmp(shadow, c + f.offset, f.count * sizeof(float)) == 0)
            {
                ++cx().stats.uniformSkips;
                continue;
            }
            memcpy(shadow, c + f.offset, f.count * sizeof(float));
            ++cx().stats.uniformCalls;
            uint32_t* o = t_split->reserve(4 + f.count);
            o[0] = SpUniform;
            o[1] = kind;
            o[2] = i;
            o[3] = f.count / 4;
            memcpy(o + 4, c + f.offset, f.count * sizeof(float));
        }
    };
    if (d.vertexConstants != p->vertexConstants && d.vertexConstants != render::NoConstants)
    {
        constants(0, d.vertexConstants, vinfo.fields, vinfo.fieldCount, 16, p->vertexValues, vinfo.constantFloats);
        p->vertexConstants = d.vertexConstants;
    }
    if (d.fragmentConstants != p->fragmentConstants && d.fragmentConstants != render::NoConstants)
    {
        constants(1, d.fragmentConstants, finfo.fields, finfo.fieldCount, 8, p->fragmentValues, finfo.constantFloats);
        p->fragmentConstants = d.fragmentConstants;
    }

    const render::Viewport& vp = frame.viewports[d.viewport];
    const GLint vw = GLint(vp.width + 0.5f), vh = GLint(vp.height + 0.5f);
    setViewport(GLint(vp.x + 0.5f), GLint(vp.y + 0.5f), vw, vh);
    if (cx().state.depthRange[0] != vp.minZ || cx().state.depthRange[1] != vp.maxZ)
    {
        gl.DepthRangef(vp.minZ, vp.maxZ);
        cx().state.depthRange[0] = vp.minZ;
        cx().state.depthRange[1] = vp.maxZ;
    }
    if (p->viewport != d.viewport)
    {
        uint32_t* o = t_split->reserve(3);
        o[0] = SpPixel;
        o[1] = word(vw > 0 ? 1.0f / float(vw) : 0.0f);
        o[2] = word(vh > 0 ? 1.0f / float(vh) : 0.0f);
        p->viewport = d.viewport;
    }

    // Textures: uploads first (they bind unit 0), then the units and their sampler objects.
    const Texture* textures[render::MaxSamplers] = {};
    const uint32_t samplers = std::min<uint32_t>(finfo.samplers, render::MaxSamplers);
    for (uint32_t i = 0; i < samplers; ++i)
    {
        const bool cube = gles::cubeSampler(render::FragmentProgram(s.fragmentProgram), i);
        Texture* t = const_cast<Texture*>(static_cast<const Texture*>(s.textures[i]));
        textures[i] = t && t->desc.cube == cube ? t : nullptr;
        if (t && textures[i] && t->splitFrame != frame.index)
        {
            t->splitFrame = frame.index;
            // Only a texture without its GL object or with writes not uploaded needs the render thread; the upload
            // from levels decoded ahead when they match the current writes, else decoded now if the budget allows.
            const uint32_t writes = t->writes.load(std::memory_order_acquire);
            if (t->name && (t->desc.target || writes == t->uploaded))
                continue;
            Staged* st = nullptr;
            if (!t->desc.target)
            {
                const uint32_t slot = frame.index % Slots;
                auto found = splitStagedOf[slot].find(t);
                st = found != splitStagedOf[slot].end() && found->second->writes == writes ? found->second : nullptr;
                if (!st && writes != t->uploaded)
                {
                    st = stageTexture(t, slot);
                    if (st)
                        splitDecodesLate.fetch_add(1, std::memory_order_relaxed);
                }
            }
            uint32_t* o = t_split->reserve(1 + PointerWords);
            o[0] = st ? SpUpload : SpPrepareTexture;
            putPointer(o + 1, st ? static_cast<const void*>(st) : static_cast<const void*>(t));
            cx().state.activeUnit = ~0u;
            cx().splitTextures[0] = reinterpret_cast<const Texture*>(~uintptr_t(0));
        }
    }
    for (uint32_t i = 0; i < samplers; ++i)
    {
        const bool cube = gles::cubeSampler(render::FragmentProgram(s.fragmentProgram), i);
        const Texture* t = textures[i];
        const GLenum target = cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
        if (cx().splitTextures[i] != t || cx().state.targets[i] != target)
        {
            if (cx().state.activeUnit != i)
            {
                gl.ActiveTexture(GL_TEXTURE0 + i);
                cx().state.activeUnit = i;
            }
            uint32_t* o = t_split->reserve(2 + PointerWords);
            o[0] = SpTexture;
            o[1] = target;
            putPointer(o + 2, t);
            cx().splitTextures[i] = t;
            cx().state.targets[i] = target;
            ++cx().stats.textureBinds;
        }
        uint32_t samplerKey = ~0u;
        if (t)
        {
            const render::Sampler& sm = s.samplers[i];
            const bool pow2 = es3 || (powerOfTwo(t->desc.width) && powerOfTwo(t->desc.height));
            const bool mips = t->desc.levels > 1 && sm.mip != render::MipNone && (es3 || t->mipComplete) && pow2;
            samplerKey = uint32_t(sm.addressU & 3) | uint32_t(sm.addressV & 3) << 2 | uint32_t(sm.filter & 3) << 4
                       | uint32_t(mips ? sm.mip & 3 : 0) << 6 | uint32_t(cube) << 8 | uint32_t(pow2) << 9;
        }
        if (cx().splitSamplers[i] != samplerKey)
        {
            uint32_t* o = t_split->reserve(3);
            o[0] = SpSampler;
            o[1] = i;
            o[2] = samplerKey;
            cx().splitSamplers[i] = samplerKey;
            ++cx().stats.samplerSets;
        }
    }

    uint8_t src = s.srcBlend, dst = s.dstBlend;
    if (src == 12 || src == 13)
    {
        dst = src == 12 ? 6 : 5;
        src = src == 12 ? 5 : 6;
    }
    const GLenum colorSrc = blendFactor(src), colorDst = blendFactor(dst);
    setBlend(s.blendEnable != 0, colorSrc, colorDst, alphaFactor(colorSrc), alphaFactor(colorDst));
    setColorMask(s.colorMask & 0xf);
    const GLenum func = s.depthFunc >= 1 && s.depthFunc <= 8 ? GL_NEVER + (s.depthFunc - 1u) : GL_ALWAYS;
    setDepth(s.depthEnable != 0, s.depthEnable && s.depthWrite, func);
    setCull(s.cullMode);

    // Vertex inputs: the inputs the program declares (a superset of what it reads after linking).
    const render::VertexLayout& layout = render::layout(s.layout);
    const uint32_t attributes = vpAttributes[s.vertexProgram];
    if (staticBuffers && planStatic(frame, d, layout, attributes))
    {
        ++cx().stats.draws;
        return;
    }
    bindArray(0);
    const uint8_t* base = static_cast<const uint8_t*>(d.vertices);
    uint32_t arrays = 0;
    for (uint32_t i = 0; i < layout.count; ++i)
    {
        const render::VertexElement& e = layout.elements[i];
        if (e.usage >= render::UsageCount || !(attributes & (1u << e.usage)))
            continue;
        GLint size;
        GLenum type;
        GLboolean normalized;
        attributeFormat(e.type, &size, &type, &normalized);
        Input& in = cx().inputs[e.usage];
        const void* pointer = base + e.offset;
        const GLsizei stride = layout.stride;
        if (in.pointer != pointer || in.buffer != 0 || in.size != size || in.type != type
            || in.normalized != normalized || in.stride != stride)
        {
            gl.VertexAttribPointer(e.usage, size, type, normalized, stride, pointer);
            in = Input{ pointer, 0, size, type, normalized, stride };
            ++cx().stats.pointerCalls;
        }
        else
        {
            ++cx().stats.pointerSkips;
        }
        arrays |= 1u << e.usage;
    }
    const uint32_t missing = attributes & ~arrays;
    setArrays(arrays);
    for (uint32_t u = 0; (missing & ~cx().genericSet) >> u; ++u)
        if ((missing & ~cx().genericSet) & (1u << u))
        {
            gl.VertexAttrib4f(u, 0.0f, 0.0f, 0.0f, 1.0f);
            cx().genericSet |= 1u << u;
        }
    if (d.indices)
    {
        bindElement(0);
        gl.DrawElements(primitiveMode(s.primitive), GLsizei(d.count), GL_UNSIGNED_SHORT, d.indices);
    }
    else
    {
        gl.DrawArrays(primitiveMode(s.primitive), 0, GLsizei(d.count));
    }
    ++cx().stats.draws;
}

// gles_static, planner: a draw whose vertices (and indices) lie whole in buffers the layer wrote once, at a whole
// vertex from the buffer's start: its generic inputs, then one SpStaticDraw. False: the draw takes client arrays.
bool Device::Impl::planStatic(const render::Frame& frame, const render::DrawCall& d, const render::VertexLayout& layout,
                              uint32_t attributes)
{
    if (!layout.stride || layout.positionT)
        return false;
    const uintptr_t vat = uintptr_t(d.vertices);
    if (vat >= uintptr_t(frame.vertices) && vat < uintptr_t(frame.vertices) + frame.vertexCapacity)
        return false;
    if (!splitBatchVerts.empty() && vat >= uintptr_t(splitBatchVerts.data())
        && vat < uintptr_t(splitBatchVerts.data()) + splitBatchVerts.size())
        return false;
    const Buffer* vb = nullptr;
    const Buffer* ib = nullptr;
    {
        LwLockGuard guard(buffersLock);
        const auto find = [this](const void* pointer) -> const Buffer* {
            const uintptr_t at = uintptr_t(pointer);
            auto it = buffers.upper_bound(at);
            if (it == buffers.begin())
                return nullptr;
            --it;
            return at < it->first + it->second->size ? it->second : nullptr;
        };
        vb = find(d.vertices);
        if (d.indices)
            ib = find(d.indices);
    }
    if (!vb || vb->writes.load(std::memory_order_acquire) > 1)
        return false;
    if (d.indices && (!ib || ib->writes.load(std::memory_order_acquire) > 1))
        return false;
    const uintptr_t vertexOffset = uintptr_t(d.vertices) - uintptr_t(vb->data);
    const uint32_t vertices = d.indices ? d.vertexCount : d.count;
    if (vertexOffset % layout.stride || vertexOffset + uint64_t(vertices) * layout.stride > vb->size
        || vertexOffset / layout.stride > 0x7fffffffu)
        return false;
    uintptr_t indexOffset = 0;
    if (d.indices)
    {
        indexOffset = uintptr_t(d.indices) - uintptr_t(ib->data);
        if ((indexOffset & 1) || indexOffset + uint64_t(d.count) * 2 > ib->size || indexOffset > 0xffffffffu)
            return false;
    }
    uint32_t arrays = 0;
    for (uint32_t i = 0; i < layout.count; ++i)
    {
        const render::VertexElement& e = layout.elements[i];
        if (e.usage < render::UsageCount && (attributes & (1u << e.usage)))
            arrays |= 1u << e.usage;
    }
    // Inputs the layout lacks read (0, 0, 0, 1): generic values are context state, the same in every vertex array.
    const uint32_t missing = attributes & ~arrays;
    for (uint32_t u = 0; (missing & ~cx().genericSet) >> u; ++u)
        if ((missing & ~cx().genericSet) & (1u << u))
        {
            gl.VertexAttrib4f(u, 0.0f, 0.0f, 0.0f, 1.0f);
            cx().genericSet |= 1u << u;
        }
    uint32_t* o = t_split->reserve(7 + 2 * PointerWords);
    o[0] = SpStaticDraw;
    putPointer(o + 1, vb);
    putPointer(o + 1 + PointerWords, d.indices ? ib : nullptr);
    o[1 + 2 * PointerWords] = uint32_t(d.state.layout) | arrays << 8;
    o[2 + 2 * PointerWords] = primitiveMode(d.state.primitive);
    o[3 + 2 * PointerWords] = d.count;
    o[4 + 2 * PointerWords] = uint32_t(indexOffset);
    o[5 + 2 * PointerWords] = uint32_t(vertexOffset / layout.stride);
    o[6 + 2 * PointerWords] = d.indices ? 1 : 0;
    return true;
}

// gles_static, render thread: the buffer's GL object with its current writes (uploaded whole when they changed),
// through GL_COPY_WRITE_BUFFER so the array and element bindings stay as they are.
GLuint Device::Impl::staticUpload(Buffer* b)
{
    const uint32_t writes = b->writes.load(std::memory_order_acquire);
    if (b->name && b->uploaded == writes)
        return b->name;
    const GLenum CopyWrite = 0x8F37;        // GL_COPY_WRITE_BUFFER (ES 3)
    if (!b->name)
        gl.GenBuffers(1, &b->name);
    const uint64_t start = hitchOn ? ticksUs() : 0;
    gl.BindBuffer(CopyWrite, b->name);
    gl.BufferData(CopyWrite, GLsizeiptr(b->size), b->data, GL_STATIC_DRAW);
    gl.BindBuffer(CopyWrite, 0);
    if (hitchOn)
        hitchUploadUs += ticksUs() - start;
    b->uploaded = writes;
    if (current == &auxCtx)
        ++auxUploads;
    splitStats.staticBytes += b->size;
    return b->name;
}

// gles_static, current context: the vertex array of a buffer pair, layout and inputs, made at first use (and left
// bound then): each input at its offset from the buffer's start, the index buffer in it.
GLuint Device::Impl::vaoFor(Buffer* vb, Buffer* ib, uint8_t layoutId, uint32_t inputs)
{
    const uint32_t ci = (current == &auxCtx) ? 1u : 0u;
    const uint32_t layoutInputs = uint32_t(layoutId) | inputs << 8;
    // In gles_pipeline, prepareFrame() and the handoff mutex synchronize static buffer writes ahead of draws.
    const std::memory_order ord = pipeline ? std::memory_order_relaxed : std::memory_order_acquire;
    const uint32_t vbWrites = vb->writes.load(ord);
    const uint32_t ibWrites = ib ? ib->writes.load(ord) : 0;
    Buffer::CachedVao& cv = vb->cachedVao[ci];
    if (cv.vao && cv.gen == cx().vaoGeneration && cv.layoutInputs == layoutInputs
        && vb->name && vb->uploaded == vbWrites
        && (!ib ? cv.ibName == 0
                : (ib->name && ib->uploaded == ibWrites && cv.ibName == ib->name && cv.ibWrites == ibWrites)))
        return cv.vao;
    const GLuint vbName = staticUpload(vb);
    const GLuint ibName = ib ? staticUpload(ib) : 0;
    const VaoKey key = { vbName, ibName, layoutInputs };
    auto it = cx().vaos.find(key);
    if (it != cx().vaos.end())
    {
        cv.vao = it->second;
        cv.ibName = ibName;
        cv.layoutInputs = layoutInputs;
        cv.vbWrites = vbWrites;
        cv.ibWrites = ibWrites;
        cv.gen = cx().vaoGeneration;
        return it->second;
    }
    GLuint vao = 0;
    gl.GenVertexArrays(1, &vao);
    if (!vao)
        return 0;
    gl.BindVertexArray(vao);
    cx().boundVao = vao;
    gl.BindBuffer(GL_ARRAY_BUFFER, vbName);
    const render::VertexLayout& layout = render::layout(layoutId);
    for (uint32_t i = 0; i < layout.count; ++i)
    {
        const render::VertexElement& e = layout.elements[i];
        if (e.usage >= render::UsageCount || !(inputs & (1u << e.usage)))
            continue;
        GLint size;
        GLenum type;
        GLboolean normalized;
        attributeFormat(e.type, &size, &type, &normalized);
        gl.VertexAttribPointer(e.usage, size, type, normalized, layout.stride,
                               reinterpret_cast<const void*>(uintptr_t(e.offset)));
        gl.EnableVertexAttribArray(e.usage);
    }
    if (ibName)
        gl.BindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibName);
    gl.BindBuffer(GL_ARRAY_BUFFER, 0);
    cx().boundArray = 0;
    cx().vaos.emplace(key, vao);
    if (split)
        ++splitStats.vaoCreates;
    cv.vao = vao;
    cv.ibName = ibName;
    cv.layoutInputs = layoutInputs;
    cv.vbWrites = vbWrites;
    cv.ibWrites = ibWrites;
    cv.gen = cx().vaoGeneration;
    return vao;
}

// A sampler object for a planned key, made at first use.
GLuint Device::Impl::splitSampler(uint32_t key)
{
    if (key >= 1024)
        return 0;
    GLuint& sampler = splitSamplerObjects[key];
    if (sampler)
        return sampler;
    const uint32_t addressU = key & 3, addressV = (key >> 2) & 3, filter = (key >> 4) & 3, mip = (key >> 6) & 3;
    const bool cube = (key >> 8) & 1, pow2 = (key >> 9) & 1;
    const auto wrap = [pow2, cube](uint32_t a) -> GLint {
        return cube || !pow2 || a == render::AddressClamp ? GL_CLAMP_TO_EDGE
             : a == render::AddressMirror ? GL_MIRRORED_REPEAT : GL_REPEAT;
    };
    const bool linear = (filter & 1) != 0;
    const GLint minFilter = mip == render::MipNone ? (linear ? GL_LINEAR : GL_NEAREST)
                          : mip == render::MipLinear ? (linear ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR)
                                                     : (linear ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST);
    gl.GenSamplers(1, &sampler);
    gl.SamplerParameteri(sampler, GL_TEXTURE_WRAP_S, wrap(addressU));
    gl.SamplerParameteri(sampler, GL_TEXTURE_WRAP_T, wrap(addressV));
    gl.SamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER, minFilter);
    gl.SamplerParameteri(sampler, GL_TEXTURE_MAG_FILTER, (filter & 2) ? GL_LINEAR : GL_NEAREST);
    return sampler;
}

// Render thread: the frame's plan replayed as the planner writes it.
void Device::Impl::replaySplit(render::Frame& frame)
{
    SplitStream& stream = splitStream;
    uint32_t block = 0, pos = 0;
    Program* real = nullptr;
    // gles_static: the vertex array bound; the planned client-array state is vertex array 0's.
    bindVao(0);
    const auto toVao0 = [this]() {
        bindVao(0);
    };
    bool ok = false;
    uint64_t waited = 0;
    std::string curPass;
    uint64_t curPassStart = 0;
    uint32_t curPassDraws = 0;
    const auto flushPass = [&]() {
        if (statsOn && curPassDraws && !curPass.empty())
        {
            cx().stats.passDraws[curPass] += curPassDraws;
            cx().stats.passUs[curPass] += ticksUs() - curPassStart;
        }
        curPassDraws = 0;
    };
    uint32_t localCommitted = 0;
    while (true)
    {
        // Wait for more of the plan: a short spin, then the condition variable.
        if (block * SplitBlockWords + pos >= localCommitted)
        {
            localCommitted = stream.committed.load(std::memory_order_acquire);
            if (block * SplitBlockWords + pos >= localCommitted)
            {
                const uint64_t start = statsOn || hitchOn ? ticksUs() : 0;
                for (int spin = 0; spin < 2000 && block * SplitBlockWords + pos >= localCommitted; ++spin)
                {
#if defined(__arm__) || defined(__aarch64__)
                    __asm__ __volatile__("yield");
#elif defined(__i386__) || defined(__x86_64__)
                    __asm__ __volatile__("pause");
#endif
                    localCommitted = stream.committed.load(std::memory_order_acquire);
                }
                while (block * SplitBlockWords + pos >= localCommitted)
                {
                    LockGuard guard(splitMutex);
                    splitWaiting.store(true, std::memory_order_seq_cst);
                    localCommitted = stream.committed.load(std::memory_order_seq_cst);
                    if (block * SplitBlockWords + pos >= localCommitted)
                        splitProgress.waitFor(2);
                    splitWaiting.store(false, std::memory_order_relaxed);
                    localCommitted = stream.committed.load(std::memory_order_acquire);
                }
                if (statsOn || hitchOn)
                    waited += ticksUs() - start;
            }
        }
        const uint32_t* r = stream.blocks[block].get() + pos;
        const uint32_t op = r[0];
        uint32_t words = 1;
        switch (SplitOp(op))
        {
        case SpNextBlock:
            ++block;
            pos = 0;
            continue;
        case SpEnd:
            flushPass();
            toVao0();
            hitchWaitUs += waited;
            if (statsOn)
            {
                splitStats.waitUs += waited;
                splitStats.words += block * SplitBlockWords + pos;
            }
            return;
        case SpViewport:
            gl.Viewport(fromWord<GLint>(r[1]), fromWord<GLint>(r[2]), fromWord<GLsizei>(r[3]), fromWord<GLsizei>(r[4]));
            words = 5;
            break;
        case SpEnable: gl.Enable(r[1]); words = 2; break;
        case SpDisable: gl.Disable(r[1]); words = 2; break;
        case SpBlendFuncSeparate: gl.BlendFuncSeparate(r[1], r[2], r[3], r[4]); words = 5; break;
        case SpColorMask: gl.ColorMask(r[1] & 1, (r[1] >> 1) & 1, (r[1] >> 2) & 1, (r[1] >> 3) & 1); words = 2; break;
        case SpDepthMask: gl.DepthMask(r[1] ? GL_TRUE : GL_FALSE); words = 2; break;
        case SpDepthFunc: gl.DepthFunc(r[1]); words = 2; break;
        case SpFrontFace: gl.FrontFace(r[1]); words = 2; break;
        case SpActiveTexture: gl.ActiveTexture(r[1]); words = 2; break;
        case SpBindBuffer: toVao0(); gl.BindBuffer(r[1], r[2]); words = 3; break;
        case SpEnableArray: toVao0(); gl.EnableVertexAttribArray(r[1]); words = 2; break;
        case SpDisableArray: toVao0(); gl.DisableVertexAttribArray(r[1]); words = 2; break;
        case SpDepthRangef: gl.DepthRangef(fromWord<float>(r[1]), fromWord<float>(r[2])); words = 3; break;
        case SpVertexAttribPointer:
            toVao0();
            gl.VertexAttribPointer(r[1], fromWord<GLint>(r[2]), r[3], r[4] ? GL_TRUE : GL_FALSE,
                                   fromWord<GLsizei>(r[5]), getPointer(r + 6));
            words = 6 + PointerWords;
            break;
        case SpVertexAttrib4f:
            gl.VertexAttrib4f(r[1], fromWord<float>(r[2]), fromWord<float>(r[3]), fromWord<float>(r[4]),
                              fromWord<float>(r[5]));
            words = 6;
            break;
        case SpDrawElements:
            toVao0();
            if (ok)
            {
                const uint64_t start = statsOn ? ticksUs() : 0;
                gl.DrawElements(r[1], fromWord<GLsizei>(r[2]), r[3], getPointer(r + 4));
                if (statsOn)
                {
                    cx().stats.drawCallUs += ticksUs() - start;
                    ++splitStats.drawElements;
                    ++curPassDraws;
                }
                ++cx().stats.draws;
            }
            words = 4 + PointerWords;
            break;
        case SpDrawArrays:
            toVao0();
            if (ok)
            {
                const uint64_t start = statsOn ? ticksUs() : 0;
                gl.DrawArrays(r[1], fromWord<GLint>(r[2]), fromWord<GLsizei>(r[3]));
                if (statsOn)
                {
                    cx().stats.drawCallUs += ticksUs() - start;
                    ++splitStats.drawArrays;
                    ++curPassDraws;
                }
                ++cx().stats.draws;
            }
            words = 4;
            break;
        case SpStaticDraw:
        {
            Buffer* vb = static_cast<Buffer*>(const_cast<void*>(getPointer(r + 1)));
            Buffer* ib = static_cast<Buffer*>(const_cast<void*>(getPointer(r + 1 + PointerWords)));
            const uint32_t* a = r + 1 + 2 * PointerWords;
            if (ok)
            {
                const GLuint vao = vaoFor(vb, a[5] ? ib : nullptr, uint8_t(a[0] & 0xff), a[0] >> 8);
                if (vao)
                {
                    if (vao != cx().boundVao)
                    {
                        bindVao(vao);
                        ++splitStats.vaoBinds;
                    }
                    const uint64_t start = statsOn ? ticksUs() : 0;
                    if (a[5])
                        gl.DrawElementsBaseVertex(a[1], GLsizei(a[2]), GL_UNSIGNED_SHORT,
                                                  reinterpret_cast<const void*>(uintptr_t(a[3])), GLint(a[4]));
                    else
                        gl.DrawArrays(a[1], GLint(a[4]), GLsizei(a[2]));
                    if (statsOn)
                    {
                        cx().stats.drawCallUs += ticksUs() - start;
                        ++curPassDraws;
                    }
                    ++cx().stats.draws;
                    ++splitStats.staticDraws;
                }
            }
            words = 7 + 2 * PointerWords;
            break;
        }
        case SpClearDepthf: gl.ClearDepthf(fromWord<float>(r[1])); words = 2; break;
        case SpClear: gl.Clear(r[1]); words = 2; break;
        case SpDiscard:
            if (gl.DiscardFramebufferEXT && r[2])
            {
                GLenum attachments[4];
                for (uint32_t i = 0; i < r[2] && i < 4; ++i)
                    attachments[i] = r[3 + i];
                gl.DiscardFramebufferEXT(r[1], GLsizei(r[2]), attachments);
            }
            words = 3 + r[2];
            break;
        case SpProgram:
        {
            Program* planned = static_cast<Program*>(const_cast<void*>(getPointer(r + 1)));
            if (!planned->real)
            {
                // Linking binds the program through the render thread's cache: keep that cache honest.
                cx().state.program = ~0u;
                planned->real = program(planned->splitVertex, planned->splitFragment, planned->splitVariant);
            }
            real = planned->real;
            ok = real && real->ok;
            if (ok)
            {
                gl.UseProgram(real->id);
                cx().state.program = ~0u;
                if (statsOn)
                    ++splitStats.programBinds;
            }
            words = 1 + PointerWords;
            break;
        }
        case SpUniform:
            if (ok)
            {
                const GLint location = r[1] ? (r[2] < 8 ? real->fragmentFields[r[2]] : -1)
                                            : (r[2] < 16 ? real->vertexFields[r[2]] : -1);
                if (location >= 0)
                {
                    gl.Uniform4fv(location, GLsizei(r[3]), reinterpret_cast<const float*>(r + 4));
                    if (statsOn)
                        ++splitStats.uniformCalls;
                }
            }
            words = 4 + r[3] * 4;
            break;
        case SpPixel:
            if (ok && real->pixel >= 0)
            {
                gl.Uniform2f(real->pixel, fromWord<float>(r[1]), fromWord<float>(r[2]));
                if (statsOn)
                    ++splitStats.pixelCalls;
            }
            words = 3;
            break;
        case SpTexture:
        {
            const Texture* t = static_cast<const Texture*>(getPointer(r + 2));
            gl.BindTexture(r[1], t ? t->name : r[1] == GL_TEXTURE_CUBE_MAP ? blackCube : black->name);
            if (statsOn)
                ++splitStats.texBinds;
            words = 2 + PointerWords;
            break;
        }
        case SpSampler:
            gl.BindSampler(r[1], r[2] == ~0u ? 0 : splitSampler(r[2]));
            if (statsOn)
                ++splitStats.samplerBinds;
            words = 3;
            break;
        case SpPrepareTexture:
        {
            // Through the render thread's caches, forgotten first (the replay bound around them).
            Texture* t = static_cast<Texture*>(const_cast<void*>(getPointer(r + 1)));
            cx().state.activeUnit = ~0u;
            for (uint32_t u = 0; u < render::MaxSamplers; ++u)
                cx().state.textures[u] = ~0u;
            prepareTexture(t);
            words = 1 + PointerWords;
            break;
        }
        case SpUpload:
        {
            const Staged* st = static_cast<const Staged*>(getPointer(r + 1));
            Texture* t = st->t;
            cx().state.activeUnit = ~0u;
            for (uint32_t u = 0; u < render::MaxSamplers; ++u)
                cx().state.textures[u] = ~0u;
            if (!t->name)
                gl.GenTextures(1, &t->name);
            if (t->uploaded != st->writes)
            {
                const uint64_t start = statsOn || hitchOn ? ticksUs() : 0;
                uploadLevels(t, st->writes, st->format, st->type, st->data.data(), st->offsets);
                if (statsOn || hitchOn)
                {
                    const uint64_t us = ticksUs() - start;
                    if (statsOn)
                        splitStats.uploadUs += us;
                    hitchUploadUs += us;
                }
                ++splitStats.uploads;
            }
            words = 1 + PointerWords;
            break;
        }
        case SpTarget:
        {
            flushPass();
            Texture* color = static_cast<Texture*>(const_cast<void*>(getPointer(r + 1)));
            Depth* depth = static_cast<Depth*>(const_cast<void*>(getPointer(r + 1 + PointerWords)));
            const uint32_t face = r[1 + 2 * PointerWords], w = r[2 + 2 * PointerWords], h = r[3 + 2 * PointerWords];
            const bool isBack = r[4 + 2 * PointerWords] != 0;
            cx().state.activeUnit = ~0u;
            for (uint32_t u = 0; u < render::MaxSamplers; ++u)
                cx().state.textures[u] = ~0u;
            cx().state.framebuffer = ~0u;
            prepareTexture(color);
            const GLuint fbo = framebuffer(color, color->name, face, depth, w, h);
            gl.BindFramebuffer(GL_FRAMEBUFFER, fbo);
            cx().state.framebuffer = fbo;
            if (statsOn)
            {
                ++splitStats.fboBinds;
                char pass[48];
                snprintf(pass, sizeof(pass), "%s%ux%u%s", isBack ? "back " : color->desc.cube ? "cube " : "",
                         unsigned(w), unsigned(h), depth ? "" : " no-depth");
                curPass = pass;
                curPassStart = ticksUs();
            }
            words = 5 + 2 * PointerWords;
            break;
        }
        default:
            toVao0();
            logError("gles: split plan: unknown operation %u in frame %u", unsigned(op), unsigned(frame.index));
            return;
        }
        pos += words;
    }
}

// The frame through the planner: garbage, the planner started, its plan replayed; the render thread's GL state
// cache forgotten afterwards (the replay bypassed it).
void Device::Impl::drawFrameSplit(render::Frame& frame)
{
    const uint64_t garbageStart = hitchOn ? ticksUs() : 0;
    collectGarbage();
    if (hitchOn)
        hitchUploadUs += ticksUs() - garbageStart;
    // The state the planner starts from: no vertex array enabled (present/overlays only use 0..1).
    gl.DisableVertexAttribArray(0);
    gl.DisableVertexAttribArray(1);
    splitStream.reset();
    {
        LockGuard guard(splitMutex);
        splitFrame = &frame;
        splitPlanPending.store(true, std::memory_order_relaxed);
        splitStart.signal();
    }
    const uint64_t start = statsOn ? ticksUs() : 0;
    replaySplit(frame);
    if (statsOn)
    {
        splitStats.replayUs += ticksUs() - start;
        ++splitStats.frames;
    }
    for (uint32_t u = 0; u < render::MaxSamplers; ++u)
        gl.BindSampler(u, 0);
    for (uint32_t i = 0; i < render::UsageCount; ++i)
        gl.DisableVertexAttribArray(i);
    forgetState(cx());
}

// ---- world_batch ---------------------------------------------------------------------------------------------------

void Device::Impl::resetBakes()
{
    for (BakeChunk& c : bakeChunks)
        if (c.buffer)
            gl.DeleteBuffers(1, &c.buffer);
    bakeChunks.clear();
    bakeOpenChunk.clear();
    bakeCache.clear();
    bakeBytes = 0;
    cx().boundArray = ~0u;
    ++worldStats.resets;
}

// Entries whose vertices or indices were in memory the game freed (their addresses can come back with other data).
void Device::Impl::dropFreedBakes()
{
    std::vector<std::pair<uintptr_t, uintptr_t>> freed;
    {
        LockGuard guard(garbageLock);
        freed.swap(freedRanges);
    }
    if (freed.empty() || bakeCache.empty())
        return;
    std::sort(freed.begin(), freed.end());
    const auto inFreed = [&freed](uintptr_t at) {
        auto it = std::upper_bound(freed.begin(), freed.end(), std::make_pair(at, ~uintptr_t(0)));
        if (it == freed.begin())
            return false;
        --it;
        return at >= it->first && at < it->second;
    };
    for (auto it = bakeCache.begin(); it != bakeCache.end();)
    {
        if (inFreed(uintptr_t(it->first.vertices)) || inFreed(uintptr_t(it->first.indices)))
        {
            it = bakeCache.erase(it);
            ++worldStats.invalidated;
        }
        else
        {
            ++it;
        }
    }
}

// Open chunks that are full (no longer open for their layout) or 60 frames old: uploaded into a new GL buffer, one
// or two per frame.
void Device::Impl::sealChunks(uint32_t frameIndex)
{
    uint32_t seals = 0;
    for (uint32_t i = 0; i < bakeChunks.size() && seals < 2; ++i)
    {
        BakeChunk& c = bakeChunks[i];
        if (c.sealed || !c.used)
            continue;
        const bool open = c.layout < bakeOpenChunk.size() && bakeOpenChunk[c.layout] == i;
        if (open && frameIndex - c.opened < 60)
            continue;
        const uint64_t start = statsOn ? ticksUs() : 0;
        gl.GenBuffers(1, &c.buffer);
        bindArray(c.buffer);
        gl.BufferData(GL_ARRAY_BUFFER, GLsizeiptr(size_t(c.used) * c.stride), c.data.data(), GL_STATIC_DRAW);
        bakeBytes -= c.data.size();
        bakeBytes += uint64_t(c.used) * c.stride;
        std::vector<uint8_t>().swap(c.data);
        c.sealed = true;
        if (open)
            bakeOpenChunk[c.layout] = ~0u;
        ++seals;
        ++worldStats.seals;
        if (statsOn)
            worldStats.sealUs += ticksUs() - start;
    }
}

// The baked copy of a static world draw: made on first use when allowNew (its vertices to world space, the rest of
// each vertex copied, the indices rebased to the chunk), null when the draw cannot be baked or is not static.
const Device::Impl::BakeEntry* Device::Impl::bake(const render::Frame& frame, const render::DrawCall& d, bool allowNew)
{
    const float* w = frame.constants + d.world;
    // An affine world matrix (last column 0, 0, 0, 1): the baked vertices keep w = 1.
    if (w[3] != 0.0f || w[7] != 0.0f || w[11] != 0.0f || w[15] != 1.0f)
        return nullptr;
    BakeKey key;
    memset(&key, 0, sizeof(key));
    key.vertices = d.vertices;
    key.indices = d.indices;
    key.count = d.count;
    key.vertexCount = d.vertexCount;
    for (int r = 0; r < 4; ++r)
        memcpy(key.world + r * 3, w + r * 4, 12);
    auto found = bakeCache.find(key);
    if (found != bakeCache.end())
    {
        // Still static: written once.
        const BakeEntry& e = found->second;
        if (e.vertexBuffer->writes.load(std::memory_order_relaxed) > 1
            || e.indexBuffer->writes.load(std::memory_order_relaxed) > 1)
            return nullptr;
        return &e;
    }
    if (!allowNew)
        return nullptr;

    // Static vertices and indices: in buffers the layer wrote once.
    const Buffer* owners[2] = {};
    {
        LwLockGuard guard(buffersLock);
        const uintptr_t at[2] = { uintptr_t(d.vertices), uintptr_t(d.indices) };
        for (int k = 0; k < 2; ++k)
        {
            auto it = buffers.upper_bound(at[k]);
            if (it == buffers.begin())
                return nullptr;
            --it;
            if (at[k] >= it->first + it->second->size || it->second->writes.load(std::memory_order_relaxed) > 1)
                return nullptr;
            owners[k] = it->second;
        }
    }
    const render::VertexLayout& layout = render::layout(d.state.layout);
    int position = -1;
    for (uint32_t i = 0; i < layout.count; ++i)
        if (layout.elements[i].usage == render::UsagePosition && layout.elements[i].type == render::TypeFloat3)
            position = int(layout.elements[i].offset);
    if (position < 0 || layout.positionT || !layout.stride || d.vertexCount == 0 || d.vertexCount > 65535)
        return nullptr;
    const uint32_t stride = layout.stride;
    if (bakeBytes + uint64_t(d.vertexCount) * stride > bakeBudget)
        return nullptr;                     // full until the next reset
    const uint64_t start = statsOn ? ticksUs() : 0;
    if (bakeOpenChunk.size() <= d.state.layout)
        bakeOpenChunk.resize(d.state.layout + 1u, ~0u);
    uint32_t chunk = bakeOpenChunk[d.state.layout];
    if (chunk == ~0u || bakeChunks[chunk].used + d.vertexCount > 65535)
    {
        BakeChunk c;
        c.layout = d.state.layout;
        c.stride = stride;
        c.opened = frame.index;
        c.data.reserve(size_t(65535) * stride);
        chunk = uint32_t(bakeChunks.size());
        bakeChunks.push_back(std::move(c));
        bakeOpenChunk[d.state.layout] = chunk;  // the previous one, now full, is sealed next frame
    }
    BakeChunk& c = bakeChunks[chunk];
    const uint8_t* src = static_cast<const uint8_t*>(d.vertices);
    const size_t at = c.data.size();
    c.data.insert(c.data.end(), src, src + size_t(d.vertexCount) * stride);
    uint8_t* out = c.data.data() + at;
    bakeBytes += size_t(d.vertexCount) * stride;
    // The world positions, and the largest difference from the game's single product on the way (precision).
    const float* vp = w + 16;
    const float* wvp = frame.constants + d.vertexConstants;     // uWvp leads the world programs' constants
    for (uint32_t i = 0; i < d.vertexCount; ++i)
    {
        float in[3], pos[3];
        memcpy(in, src + size_t(i) * stride + position, sizeof(in));
        for (int k = 0; k < 3; ++k)
            pos[k] = in[0] * w[k] + in[1] * w[4 + k] + in[2] * w[8 + k] + w[12 + k];
        memcpy(out + size_t(i) * stride + position, pos, sizeof(pos));
        if (statsOn && (i & 15) == 0)
        {
            for (int k = 0; k < 4; ++k)
            {
                const float direct = in[0] * wvp[k] + in[1] * wvp[4 + k] + in[2] * wvp[8 + k] + wvp[12 + k];
                const float twoStep = pos[0] * vp[k] + pos[1] * vp[4 + k] + pos[2] * vp[8 + k] + vp[12 + k];
                const float scale = std::max(1.0f, std::fabs(direct));
                worldStats.worstError = std::max(worldStats.worstError, std::fabs(direct - twoStep) / scale);
            }
        }
    }
    BakeEntry entry;
    entry.chunk = chunk;
    entry.vertexBuffer = owners[0];
    entry.indexBuffer = owners[1];
    entry.indices.resize(d.count);
    for (uint32_t i = 0; i < d.count; ++i)
        entry.indices[i] = uint16_t(d.indices[i] + c.used);
    c.used += d.vertexCount;
    ++worldStats.bakes;
    if (statsOn)
        worldStats.bakeUs += ticksUs() - start;
    return &bakeCache.emplace(key, std::move(entry)).first->second;
}

// A scene's draws in order; its opaque static world draws baked and, per material and chunk, drawn as one where
// the group's first draw was (opaque and depth tested: the same image up to ties at equal depth and rounding).
void Device::Impl::drawSceneWorld(render::Frame& frame, const render::Scene& scene)
{
    const uint64_t start = statsOn ? ticksUs() : 0;
    candidates.clear();
    groupOfDraw.assign(scene.drawCount, -1);
    uint32_t bakesLeft = 256;                       // new bakes per scene, to spread the first ones over frames
    const uint64_t bakeBefore = worldStats.bakeUs;
    for (uint32_t n = 0; n < scene.drawCount; ++n)
    {
        const render::DrawCall& d = frame.draws[scene.firstDraw + n];
        const uint8_t vp = d.state.vertexProgram;
        if (!d.count || !d.indices || d.world == render::NoConstants || d.state.blendEnable
            || d.state.primitive != render::PrimitiveTriangles
            || !(vp == render::VpWorld || vp == render::VpWorldReflect) || d.vertexConstants == render::NoConstants)
            continue;
        const uintptr_t at = uintptr_t(d.vertices);
        if (at >= uintptr_t(frame.vertices) && at < uintptr_t(frame.vertices) + frame.vertexCapacity)
            continue;
        ++worldStats.candidates;
        const size_t before = bakeCache.size();
        const BakeEntry* e = bake(frame, d, bakesLeft > 0);
        if (bakeCache.size() != before)
            --bakesLeft;
        if (!e)
        {
            ++worldStats.unbaked;
            continue;
        }
        if (!bakeChunks[e->chunk].sealed)
        {
            ++worldStats.pending;
            continue;
        }
        ++worldStats.baked;
        // Material: state, viewport, chunk, fragment constants, the vertex constants but uWvp, the view-projection.
        uint64_t key = hashWords(0x84222325CBF29CE4ull, &d.state, offsetof(render::DrawState, pad));
        key = hashWords(key, &d.viewport, sizeof(d.viewport));
        key = hashWords(key, &e->chunk, sizeof(e->chunk));
        if (d.fragmentConstants != render::NoConstants)
            key = hashWords(key, frame.constants + d.fragmentConstants,
                            render::fragmentProgram(render::FragmentProgram(d.state.fragmentProgram)).constantFloats * 4);
        const render::VertexProgramInfo& vinfo = render::vertexProgram(render::VertexProgram(vp));
        for (uint32_t f = 0; f < vinfo.fieldCount; ++f)
            if (vinfo.fields[f].offset != 0)    // uWvp is the first field (offset 0) of the world programs
                key = hashWords(key, frame.constants + d.vertexConstants + vinfo.fields[f].offset,
                                vinfo.fields[f].count * 4);
        key = hashWords(key, frame.constants + d.world + 16, 64);
        candidates.push_back(Candidate{ key, n, e });
    }
    // Groups: runs of one key, in draw order inside; each drawn at its first draw.
    std::sort(candidates.begin(), candidates.end());
    groupEnd.resize(candidates.size());
    for (uint32_t i = 0; i < candidates.size();)
    {
        uint32_t j = i + 1;
        while (j < candidates.size() && candidates[j].key == candidates[i].key)
            ++j;
        groupEnd[i] = j;
        groupOfDraw[candidates[i].n] = int32_t(i);
        for (uint32_t k = i + 1; k < j; ++k)
            groupOfDraw[candidates[k].n] = -2;
        i = j;
    }
    if (statsOn)
        worldStats.mergeUs += ticksUs() - start - (worldStats.bakeUs - bakeBefore);

    for (uint32_t n = 0; n < scene.drawCount; ++n)
    {
        const render::DrawCall& d = frame.draws[scene.firstDraw + n];
        if (!d.count)
            continue;
        const int32_t g = groupOfDraw[n];
        if (g == -2)
            continue;
        if (g == -1 || groupEnd[g] - uint32_t(g) == 1)
        {
            draw(frame, d);
            if (g >= 0)
                ++worldStats.glDraws;
            continue;
        }
        const uint64_t mergeStart = statsOn ? ticksUs() : 0;
        mergeIndices.clear();
        for (uint32_t k = uint32_t(g); k < groupEnd[g]; ++k)
            mergeIndices.insert(mergeIndices.end(), candidates[k].entry->indices.begin(),
                                candidates[k].entry->indices.end());
        const render::VertexProgramInfo& vinfo =
            render::vertexProgram(render::VertexProgram(d.state.vertexProgram));
        mergeConstants.assign(frame.constants + d.vertexConstants,
                              frame.constants + d.vertexConstants + vinfo.constantFloats);
        memcpy(mergeConstants.data(), frame.constants + d.world + 16, 64);  // uWvp = the view-projection
        const uint32_t chunk = candidates[g].entry->chunk;
        render::DrawCall merged = d;
        merged.indices = mergeIndices.data();
        merged.count = uint32_t(mergeIndices.size());
        merged.vertexCount = bakeChunks[chunk].used;
        if (statsOn)
            worldStats.mergeUs += ticksUs() - mergeStart;
        vertexOverride = mergeConstants.data();
        bakedBuffer = bakeChunks[chunk].buffer;
        draw(frame, merged);
        vertexOverride = nullptr;
        bakedBuffer = 0;
        ++worldStats.glDraws;
        worldStats.merged += groupEnd[g] - uint32_t(g);
        worldStats.indices += merged.count;
    }
}

// ---- world_batch_test ----------------------------------------------------------------------------------------------

// A scene's draws in order, each group of opaque static world draws of one material drawn once where its first draw
// was (opaque, depth tested: the same image up to ties at equal depth and rounding).
void Device::Impl::drawSceneBatched(render::Frame& frame, const render::Scene& scene)
{
    struct Group
    {
        uint64_t key;
        std::vector<uint32_t> members;
    };
    std::vector<Group> groups;
    std::unordered_map<uint64_t, size_t> index;
    std::vector<int32_t> groupOf(scene.drawCount, -1);
    const uint64_t start = statsOn ? ticksUs() : 0;
    for (uint32_t n = 0; n < scene.drawCount; ++n)
    {
        const render::DrawCall& d = frame.draws[scene.firstDraw + n];
        const uint8_t vp = d.state.vertexProgram;
        if (!d.count || !d.indices || d.state.blendEnable || d.state.primitive != render::PrimitiveTriangles
            || !(vp == render::VpWorld || vp == render::VpWorldReflect) || d.vertexConstants == render::NoConstants
            || !clipShaders[vp] || d.vertexCount == 0 || d.vertexCount > 65535)
            continue;
        const uintptr_t at = uintptr_t(d.vertices);
        if (at >= uintptr_t(frame.vertices) && at < uintptr_t(frame.vertices) + frame.vertexCapacity)
            continue;
        const render::VertexLayout& layout = render::layout(d.state.layout);
        bool float3 = false;
        for (uint32_t i = 0; i < layout.count; ++i)
            float3 = float3 || (layout.elements[i].usage == render::UsagePosition
                                && layout.elements[i].type == render::TypeFloat3);
        if (!float3 || layout.positionT)
            continue;
        // Material: state, viewport, the fragment constants and the vertex constants but uWvp.
        uint64_t key = 1469598103934665603ull;
        const auto mix = [&key](const void* p, size_t bytes) {
            const uint8_t* b = static_cast<const uint8_t*>(p);
            for (size_t i = 0; i < bytes; ++i)
                key = (key ^ b[i]) * 1099511628211ull;
        };
        mix(&d.state, offsetof(render::DrawState, pad));
        mix(&d.viewport, sizeof(d.viewport));
        if (d.fragmentConstants != render::NoConstants)
            mix(frame.constants + d.fragmentConstants,
                render::fragmentProgram(render::FragmentProgram(d.state.fragmentProgram)).constantFloats * 4);
        const render::VertexProgramInfo& vinfo = render::vertexProgram(render::VertexProgram(vp));
        for (uint32_t f = 0; f < vinfo.fieldCount; ++f)
            if (strcmp(vinfo.fields[f].name, "uWvp") != 0)
                mix(frame.constants + d.vertexConstants + vinfo.fields[f].offset, vinfo.fields[f].count * 4);
        ++batchStats.candidates;
        auto found = index.emplace(key, groups.size());
        const size_t g = found.first->second;
        if (found.second)
            groups.push_back(Group{ key, {} });
        groups[g].members.push_back(n);
        groupOf[n] = int32_t(g);
    }
    if (statsOn)
        batchStats.cpuUs += ticksUs() - start;
    batchStats.groups += uint32_t(groups.size());
    std::vector<bool> drawn(groups.size(), false);
    for (uint32_t n = 0; n < scene.drawCount; ++n)
    {
        const render::DrawCall& d = frame.draws[scene.firstDraw + n];
        if (!d.count)
            continue;
        const int32_t g = groupOf[n];
        if (g < 0)
        {
            draw(frame, d);
            continue;
        }
        if (drawn[g])
            continue;
        drawn[g] = true;
        if (groups[g].members.size() == 1)
        {
            draw(frame, d);
            ++batchStats.glDraws;
            continue;
        }
        drawMerged(frame, groups[g].members, scene);
    }
}

// The members' vertices to clip space (x, y, z, 1) * uWvp, their other attributes copied, the indices rebased; drawn
// in pieces of up to 65535 vertices.
void Device::Impl::drawMerged(render::Frame& frame, const std::vector<uint32_t>& members, const render::Scene& scene)
{
    const render::DrawCall& first = frame.draws[scene.firstDraw + members[0]];
    const render::VertexLayout& layout = render::layout(first.state.layout);
    uint32_t positionOffset = 0;
    for (uint32_t i = 0; i < layout.count; ++i)
        if (layout.elements[i].usage == render::UsagePosition)
            positionOffset = layout.elements[i].offset;
    const render::VertexProgramInfo& vinfo = render::vertexProgram(render::VertexProgram(first.state.vertexProgram));
    uint32_t wvpOffset = 0;
    for (uint32_t f = 0; f < vinfo.fieldCount; ++f)
        if (strcmp(vinfo.fields[f].name, "uWvp") == 0)
            wvpOffset = vinfo.fields[f].offset;
    const uint32_t stride = layout.stride;
    size_t m = 0;
    while (m < members.size())
    {
        const uint64_t start = statsOn ? ticksUs() : 0;
        batchPositions.clear();
        batchVertices.clear();
        batchIndices.clear();
        uint32_t vertices = 0, joined = 0;
        for (; m < members.size(); ++m)
        {
            const render::DrawCall& d = frame.draws[scene.firstDraw + members[m]];
            if (vertices + d.vertexCount > 65535)
                break;
            const float* w = frame.constants + d.vertexConstants + wvpOffset;
            const uint8_t* src = static_cast<const uint8_t*>(d.vertices);
            const size_t at = batchPositions.size();
            batchPositions.resize(at + size_t(d.vertexCount) * 4);
            float* out = batchPositions.data() + at;
            for (uint32_t i = 0; i < d.vertexCount; ++i)
            {
                float pos[3];
                memcpy(pos, src + size_t(i) * stride + positionOffset, sizeof(pos));
                for (int c = 0; c < 4; ++c)
                    out[i * 4 + c] = pos[0] * w[c] + pos[1] * w[4 + c] + pos[2] * w[8 + c] + w[12 + c];
            }
            batchVertices.insert(batchVertices.end(), src, src + size_t(d.vertexCount) * stride);
            const size_t ib = batchIndices.size();
            batchIndices.resize(ib + d.count);
            for (uint32_t i = 0; i < d.count; ++i)
                batchIndices[ib + i] = uint16_t(d.indices[i] + vertices);
            vertices += d.vertexCount;
            ++joined;
        }
        if (!joined)
        {
            // One member over the limit on its own: drawn as it is.
            draw(frame, frame.draws[scene.firstDraw + members[m]]);
            ++m;
            ++batchStats.glDraws;
            continue;
        }
        render::DrawCall merged = first;
        merged.vertices = batchVertices.data();
        merged.indices = batchIndices.data();
        merged.count = uint32_t(batchIndices.size());
        merged.vertexCount = vertices;
        if (statsOn)
            batchStats.cpuUs += ticksUs() - start;
        const uint64_t drawStart = statsOn ? ticksUs() : 0;
        clipPositions = batchPositions.data();
        draw(frame, merged);
        clipPositions = nullptr;
        if (statsOn)
            batchStats.drawUs += ticksUs() - drawStart;
        ++batchStats.glDraws;
        batchStats.merged += joined;
        batchStats.vertices += vertices;
    }
}

// Scenes [first, end) of a frame, on the calling thread's context.
void Device::Impl::drawScenes(render::Frame& frame, uint32_t first, uint32_t end)
{
    Slot& slot = slots[frame.index % Slots];
    cx().drawIndex = frame.index;
    cx().lastDrawViewport = 0xffff;
    for (uint32_t i = first; i < end; ++i)
    {
        const render::Scene& scene = frame.scenes[i];
        Texture* color = scene.target.color ? const_cast<Texture*>(static_cast<const Texture*>(scene.target.color))
                                            : slot.offscreen;
        if (!color)
            continue;
        // Scenes whose draws never test depth (filter passes, the HUD) need none.
        bool depthUsed = scene.target.depth && scene.depthCleared;
        for (uint32_t n = 0; n < scene.drawCount && scene.target.depth && !depthUsed; ++n)
            depthUsed = frame.draws[scene.firstDraw + n].state.depthEnable != 0;
        Depth* depth = depthUsed ? const_cast<Depth*>(static_cast<const Depth*>(scene.target.depth)) : nullptr;
        const uint32_t face = scene.target.face < 6 ? scene.target.face : 0;
        if (!pipeline)
            prepareTexture(color);
        if (current == &mainCtx && pendingAuxFence && scene.target.color
            && color->versioned.load(std::memory_order_relaxed))
            consumeAuxFence();
        GLuint colorName = color->name;
        if (pipeline && scene.target.color)
        {
            uint8_t skipMask = 0;
            if (pipeSkipCopy)
            {
                for (uint32_t k = first; k < end; ++k)
                {
                    if (frame.scenes[k].target.color == scene.target.color)
                    {
                        const uint32_t f = color->desc.cube
                                         ? (frame.scenes[k].target.face < 6 ? frame.scenes[k].target.face : 0) : 0;
                        skipMask |= uint8_t(1u << f);
                    }
                }
            }
            colorName = writeName(color, frame.index, skipMask);
        }
        bindFramebuffer(framebuffer(color, colorName, face, depth, scene.width, scene.height));
        if (statsOn && scene.drawCount)
        {
            char pass[48];
            snprintf(pass, sizeof(pass), "%s%ux%u%s", !scene.target.color ? "back " : color->desc.cube ? "cube " : "",
                     unsigned(scene.width), unsigned(scene.height), depth ? "" : " no-depth");
            cx().stats.passDraws[pass] += scene.drawCount;
        }
        if (depth && scene.depthCleared)
        {
            setDepth(cx().state.depthTest == 1, true, cx().state.depthFunc ? cx().state.depthFunc : GL_LESS);
            gl.ClearDepthf(scene.clearDepth);
            gl.Clear(GL_DEPTH_BUFFER_BIT);
        }
        if (drawAnalysis)
            countMerges(frame, scene);
        if (worldBatch)
        {
            drawSceneWorld(frame, scene);
        }
        else if (worldBatchTest && !vbo)
        {
            drawSceneBatched(frame, scene);
        }
        else
        {
            std::vector<uint32_t>& order = cx().sceneOrder;
            order.clear();
            order.reserve(scene.drawCount);
            for (uint32_t n = 0; n < scene.drawCount; ++n)
                if (frame.draws[scene.firstDraw + n].count)
                    order.push_back(n);
            const Slot::StaticRef* staticRefs = (staticBuffers && pipeline && slot.staticRefs.size() == frame.drawCount)
                                              ? slot.staticRefs.data() : nullptr;
            sortSceneOpaque(frame, scene, depth != nullptr, order, cx().sortItems, staticRefs);
            size_t batchUsed = 0;
            cx().lastRasterBits = ~0ull;
            const uint32_t count = uint32_t(order.size());
            for (uint32_t k = 0; k < count; ++k)
            {
                const uint32_t drawIdx = scene.firstDraw + order[k];
                const render::DrawCall& d = frame.draws[drawIdx];
                render::DrawCall merged;
                const uint32_t mergedCount = (batch2d && !d.indices)
                                           ? mergeSceneBatch2d(frame, scene, order, k, cx().batchVerts,
                                                               batchUsed, &merged)
                                           : 0;
                if (mergedCount >= 2)
                {
                    draw(frame, merged, nullptr);
                    k += mergedCount - 1;
                }
                else
                {
                    const Slot::StaticRef* sr = staticRefs ? &staticRefs[drawIdx] : nullptr;
                    uint32_t extra = 0;
                    uint32_t totalCount = d.count;
                    if (mergeStatic && sr && sr->vb && sr->ib && d.indices
                        && d.state.primitive == render::PrimitiveTriangles && d.count > 0 && (d.count % 3) == 0)
                    {
                        while (k + extra + 1 < count)
                        {
                            const uint32_t nextDrawIdx = scene.firstDraw + order[k + extra + 1];
                            const render::DrawCall& d2 = frame.draws[nextDrawIdx];
                            const Slot::StaticRef& sr2 = staticRefs[nextDrawIdx];
                            if (sr2.vb != sr->vb || sr2.ib != sr->ib || sr2.vbOff != sr->vbOff
                                || d2.viewport != d.viewport || d2.vertexConstants != d.vertexConstants
                                || d2.fragmentConstants != d.fragmentConstants
                                || d2.count == 0 || (d2.count % 3) != 0
                                || sr2.ibOff != sr->ibOff + totalCount * 2u
                                || memcmp(&d2.state, &d.state, sizeof(d.state)) != 0)
                                break;
                            totalCount += d2.count;
                            ++extra;
                        }
                    }
                    if (extra)
                    {
                        render::DrawCall combined = d;
                        combined.count = totalCount;
                        draw(frame, combined, sr);
                        k += extra;
                        cx().stats.mergedStaticDraws += extra;
                    }
                    else
                    {
                        draw(frame, d, sr);
                    }
                }
            }
        }
        // The depth is not needed after the frame's last scene that uses it.
        if (depth && gl.DiscardFramebufferEXT)
        {
            bool later = false;
            for (uint32_t k = i + 1; k < frame.sceneCount && !later; ++k)
                later = frame.scenes[k].target.depth == scene.target.depth && !frame.scenes[k].depthCleared;
            if (!later)
            {
                const GLenum attachment = GL_DEPTH_ATTACHMENT;
                gl.DiscardFramebufferEXT(GL_FRAMEBUFFER, 1, &attachment);
            }
        }
        if (flushFbo && current == &mainCtx && scene.drawCount >= 128 && i + 1 < end
            && frame.scenes[i + 1].target.color != scene.target.color)
            gl.Flush();
    }
}


// ---- Render threads: versioned targets and the second context (gles_pipeline) -------------------------------------

GLuint Device::Impl::sampleName(const Texture* t, uint32_t frame) const
{
    if (!t->desc.target || !t->versioned.load(std::memory_order_acquire))
        return t->name;
    uint32_t bestW = 0;
    GLuint bestName = t->name;
    for (uint32_t v = 0; v < Texture::VersionCount; ++v)
    {
        const uint32_t w = t->written[v].load(std::memory_order_acquire);
        if (w && w <= frame && w >= bestW)
        {
            bestW = w;
            bestName = t->versions[v];
        }
    }
    return bestName;
}

GLuint Device::Impl::writeName(Texture* t, uint32_t frame, uint8_t skipCopyMask)
{
    if (!t->versioned.load(std::memory_order_acquire))
        return t->name;
    uint32_t w[Texture::VersionCount];
    for (uint32_t v = 0; v < Texture::VersionCount; ++v)
    {
        w[v] = t->written[v].load(std::memory_order_acquire);
        if (w[v] == frame)
            return t->versions[v];
    }
    // The frame's first write goes to the oldest written version (last read at latest by frame - 3), continuing
    // from the newest completed version <= frame - 1.
    uint32_t o = 0;
    for (uint32_t v = 1; v < Texture::VersionCount; ++v)
        if (w[v] < w[o])
            o = v;
    uint32_t s = 0;
    uint32_t bestW = 0;
    for (uint32_t v = 0; v < Texture::VersionCount; ++v)
    {
        if (w[v] && w[v] <= frame - 1 && w[v] >= bestW)
        {
            bestW = w[v];
            s = v;
        }
    }
    if (w[s] > w[o])
    {
        const uint8_t allMask = t->desc.cube ? 0x3fu : 0x1u;
        const uint8_t copyMask = pipeSkipCopy ? uint8_t(allMask & ~skipCopyMask) : allMask;
        if (copyMask)
            copyTexture(t, t->versions[s], t->versions[o], copyMask);
    }
    t->written[o].store(frame, std::memory_order_release);
    return t->versions[o];
}

void Device::Impl::copyTexture(const Texture* t, GLuint from, GLuint to, uint8_t faceMask)
{
    if (!faceMask)
        return;
    const uint64_t t0 = (statsOn && current == &auxCtx) ? ticksUs() : 0;
    Ctx& c = cx();
    if (!c.copyFramebuffers[0])
        gl.GenFramebuffers(2, c.copyFramebuffers);
    const uint32_t faces = t->desc.cube ? 6 : 1;
    for (uint32_t face = 0; face < faces; ++face)
    {
        if (!(faceMask & (1u << face)))
            continue;
        const GLenum image = t->desc.cube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : GL_TEXTURE_2D;
        gl.BindFramebuffer(ReadFramebuffer, c.copyFramebuffers[0]);
        gl.FramebufferTexture2D(ReadFramebuffer, GL_COLOR_ATTACHMENT0, image, from, 0);
        gl.BindFramebuffer(DrawFramebuffer, c.copyFramebuffers[1]);
        gl.FramebufferTexture2D(DrawFramebuffer, GL_COLOR_ATTACHMENT0, image, to, 0);
        gl.BlitFramebuffer(0, 0, t->desc.width, t->desc.height, 0, 0, t->desc.width, t->desc.height,
                           GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    c.state.framebuffer = ~0u;
    if (statsOn && current == &auxCtx)
        auxStats.copyTexUs += ticksUs() - t0;
}

// A target the second context will write: 3 versioned GL textures (versions[0] holds up to frame - 1).
void Device::Impl::makeVersioned(Texture* t, uint32_t frame)
{
    const render::TextureDesc& d = t->desc;
    const GLenum target = d.cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
    t->versions[0] = t->name;
    for (uint32_t v = 1; v < Texture::VersionCount; ++v)
    {
        gl.GenTextures(1, &t->versions[v]);
        bindTexture(0, target, t->versions[v], true);
        if (d.cube)
            for (GLenum face = 0; face < 6; ++face)
                gl.TexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, 0, GL_RGBA, d.width, d.height, 0, GL_RGBA,
                              GL_UNSIGNED_BYTE, nullptr);
        else
            gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, d.width, d.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        gl.TexParameteri(target, TextureMaxLevel, 0);
        gl.TexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        gl.TexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl.TexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl.TexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    t->written[0].store(frame - 1, std::memory_order_relaxed);
    for (uint32_t v = 1; v < Texture::VersionCount; ++v)
        t->written[v].store(0, std::memory_order_relaxed);
    t->versioned.store(true, std::memory_order_release);
}

// The sampler object of a draw's sampler state on a texture: the state draw() would set with glTexParameteri.
GLuint Device::Impl::samplerObject(const Texture* t, const render::Sampler& sm, bool cube)
{
    const bool pow2 = es3 || (powerOfTwo(t->desc.width) && powerOfTwo(t->desc.height));
    const bool mips = t->desc.levels > 1 && sm.mip != render::MipNone && (es3 || t->mipComplete) && pow2;
    const uint32_t key = uint32_t(sm.addressU & 3) | uint32_t(sm.addressV & 3) << 2 | uint32_t(sm.filter & 3) << 4
                       | uint32_t(mips ? sm.mip & 3 : 0) << 6 | uint32_t(cube) << 8 | uint32_t(pow2) << 9;
    if (key >= 1024)
        return 0;
    GLuint& cached = cx().samplerObjects[key];
    if (cached)
        return cached;
    const auto wrap = [pow2, cube](uint8_t a) -> GLint {
        return cube || !pow2 || a == render::AddressClamp ? GL_CLAMP_TO_EDGE
             : a == render::AddressMirror ? GL_MIRRORED_REPEAT : GL_REPEAT;
    };
    const bool linear = (sm.filter & 1) != 0;
    const GLint minFilter = !mips ? (linear ? GL_LINEAR : GL_NEAREST)
                          : sm.mip == render::MipLinear ? (linear ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR)
                                                        : (linear ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST);
    GLuint sampler = 0;
    gl.GenSamplers(1, &sampler);
    gl.SamplerParameteri(sampler, GL_TEXTURE_WRAP_S, wrap(sm.addressU));
    gl.SamplerParameteri(sampler, GL_TEXTURE_WRAP_T, wrap(sm.addressV));
    gl.SamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER, minFilter);
    gl.SamplerParameteri(sampler, GL_TEXTURE_MAG_FILTER, (sm.filter & 2) ? GL_LINEAR : GL_NEAREST);
    cached = sampler;
    return sampler;
}

void Device::Impl::bindSampler(uint32_t unit, GLuint sampler)
{
    if (cx().samplers[unit] != sampler)
    {
        gl.BindSampler(unit, sampler);
        cx().samplers[unit] = sampler;
    }
}

void Device::Impl::resolveStaticRefs(render::Frame& frame)
{
    Slot& slot = slots[frame.index % Slots];
    slot.staticRefs.assign(frame.drawCount, Slot::StaticRef{});
    const uintptr_t arenaBase = uintptr_t(frame.vertices);
    const uintptr_t arenaEnd = arenaBase + frame.vertexCapacity;
    const auto inArena = [arenaBase, arenaEnd](const void* p) {
        const uintptr_t at = uintptr_t(p);
        return at >= arenaBase && at < arenaEnd;
    };
    LwLockGuard guard(buffersLock);
    Buffer* lastVb = nullptr;
    Buffer* lastIb = nullptr;
    const auto findBuf = [this](const void* pointer, Buffer*& last) -> Buffer* {
        const uintptr_t at = uintptr_t(pointer);
        if (last && at >= uintptr_t(last->data) && at < uintptr_t(last->data) + last->size)
            return last;
        auto it = buffers.upper_bound(at);
        if (it == buffers.begin())
            return nullptr;
        --it;
        if (at < it->first + it->second->size)
        {
            last = it->second;
            return last;
        }
        return nullptr;
    };
    for (uint32_t i = 0; i < frame.drawCount; ++i)
    {
        const render::DrawCall& d = frame.draws[i];
        if (!d.count || inArena(d.vertices) || (d.indices && inArena(d.indices)))
            continue;
        const render::VertexLayout& layout = render::layout(d.state.layout);
        if (!layout.stride)
            continue;
        Buffer* vb = findBuf(d.vertices, lastVb);
        if (!vb || vb->writes.load(std::memory_order_acquire) > 1)
            continue;
        const uintptr_t vbOff = uintptr_t(d.vertices) - uintptr_t(vb->data);
        const uint32_t vertices = d.indices ? d.vertexCount : d.count;
        if (vbOff % layout.stride || vbOff + uint64_t(vertices) * layout.stride > vb->size
            || vbOff / layout.stride > 0x7fffffffu)
            continue;
        Buffer* ib = nullptr;
        uintptr_t ibOff = 0;
        if (d.indices)
        {
            ib = findBuf(d.indices, lastIb);
            if (!ib || ib->writes.load(std::memory_order_acquire) > 1)
                continue;
            ibOff = uintptr_t(d.indices) - uintptr_t(ib->data);
            if ((ibOff & 1) || ibOff + uint64_t(d.count) * 2 > ib->size || ibOff > 0xffffffffu)
                continue;
        }
        slot.staticRefs[i] = Slot::StaticRef{ vb, ib, uint32_t(vbOff), uint32_t(ibOff) };
    }
}

int Device::Impl::pipeResolveEntry(void* self)
{
    if (perf::enabled())
        perf::trackThread("gles_prep");
    static_cast<Impl*>(self)->pipeResolveRun();
    return 0;
}

void Device::Impl::pipeResolveRun()
{
    while (true)
    {
        render::Frame* frame = nullptr;
        {
            LockGuard guard(pipeResolveMutex);
            while (!pipeResolveStop && pipeResolveQueue.empty())
                pipeResolveWake.wait();
            if (pipeResolveStop && pipeResolveQueue.empty())
                break;
            frame = pipeResolveQueue.front();
            pipeResolveQueue.pop_front();
        }
        if (frame->resolve)
        {
            frame->resolve(*frame);
            frame->resolve = nullptr;
        }
        if (staticBuffers)
            resolveStaticRefs(*frame);
        {
            LockGuard guard(pipeResolveMutex);
            slots[frame->index % Slots].preResolved.store(true, std::memory_order_release);
            pipeResolveDone.broadcast();
        }
    }
}

// Second context, before any draw of a frame: the GL objects of its targets and depths, and every texture its draws
// read uploaded. The main context then only draws.
void Device::Impl::prepareFrame(render::Frame& frame)
{
    Slot& slot = slots[frame.index % Slots];
    if (slot.offscreen)
        prepareTexture(slot.offscreen);
    for (uint32_t i = 0; i < frame.sceneCount; ++i)
    {
        const render::Scene& scene = frame.scenes[i];
        if (scene.target.color)
            prepareTexture(const_cast<Texture*>(static_cast<const Texture*>(scene.target.color)));
        if (scene.target.depth)
            renderbuffer(const_cast<Depth*>(static_cast<const Depth*>(scene.target.depth)));
    }
    for (uint32_t i = 0; i < frame.drawCount; ++i)
    {
        const render::DrawCall& d = frame.draws[i];
        if (!d.count)
            continue;
        for (const render::TextureStorage* t : d.state.textures)
        {
            if (!t)
                continue;
            Texture* tx = const_cast<Texture*>(static_cast<const Texture*>(t));
            if (!tx->name || (!tx->desc.target && tx->writes.load(std::memory_order_acquire) != tx->uploaded))
                prepareTexture(tx);
        }
    }
    if (!staticBuffers)
        return;
    if (!pipePreResolve)
        resolveStaticRefs(frame);
    for (const Slot::StaticRef& sr : slot.staticRefs)
    {
        if (!sr.vb)
            continue;
        if (!sr.vb->name || sr.vb->uploaded != sr.vb->writes.load(std::memory_order_acquire))
            staticUpload(sr.vb);
        if (sr.ib && (!sr.ib->name || sr.ib->uploaded != sr.ib->writes.load(std::memory_order_acquire)))
            staticUpload(sr.ib);
    }
}

// The frame's leading reflection scenes (cube faces and targets smaller than the back buffer) the second context
// draws: [0, split). 0 when they depend on what the main context draws in this frame or the one before (a target it
// writes sampled or written there, a depth it uses): the main context then draws the whole frame. Sets
// *mainWritesVersioned when the main context writes a versioned target, and *newVersions when a target becomes one.
uint32_t Device::Impl::planSplit(const render::Frame& frame, uint32_t* leadOut, bool* mainWritesVersioned,
                                 bool* newVersions)
{
    *leadOut = 0;
    *mainWritesVersioned = false;
    *newVersions = false;
    Slot& slot = slots[frame.index % Slots];
    const auto depthOf = [&frame](const render::Scene& scene) -> const void* {
        bool used = scene.target.depth && scene.depthCleared;
        for (uint32_t n = 0; n < scene.drawCount && scene.target.depth && !used; ++n)
            used = frame.draws[scene.firstDraw + n].state.depthEnable != 0;
        return used ? scene.target.depth : nullptr;
    };
    const auto has = [](const std::vector<const void*>& v, const void* p) {
        return p && std::find(v.begin(), v.end(), p) != v.end();
    };
    const auto reflection = [&frame](uint32_t i) {
        const render::Scene& scene = frame.scenes[i];
        const Texture* c = static_cast<const Texture*>(scene.target.color);
        return c && (c->desc.cube || scene.width < frame.width || scene.height < frame.height);
    };
    // The reflection run: after up to 4 other scenes (the game clears the back buffer first), which the main context
    // keeps and draws after the run's draws on the GPU, so they must not depend on each other.
    uint32_t origLead = 0;
    while (origLead < frame.sceneCount && origLead < 4 && !reflection(origLead))
        ++origLead;
    uint32_t origSplit = origLead;
    while (origSplit < frame.sceneCount && reflection(origSplit))
        ++origSplit;
    if (origSplit == origLead)
        origLead = origSplit = 0;

    std::vector<const void*> mainWritten, mainDepths, auxWritten, auxDepths;
    const auto collect = [&](uint32_t from, uint32_t to) {
        mainWritten.assign(1, slot.offscreen);
        mainDepths.clear();
        auxWritten.clear();
        auxDepths.clear();
        for (uint32_t i = 0; i < frame.sceneCount; ++i)
        {
            const render::Scene& scene = frame.scenes[i];
            const void* color = scene.target.color ? scene.target.color : slot.offscreen;
            const bool aux = i >= from && i < to;
            (aux ? auxWritten : mainWritten).push_back(color);
            if (const void* d = depthOf(scene))
                (aux ? auxDepths : mainDepths).push_back(d);
        }
    };
    const auto checkSplit = [&](uint32_t from, uint32_t to, bool allowBalanced, bool* prevOut) -> const char* {
        collect(from, to);
        for (uint32_t i = 0; i < from; ++i)
        {
            if (allowBalanced && i >= origLead)
                continue;
            const render::Scene& scene = frame.scenes[i];
            for (uint32_t n = 0; n < scene.drawCount; ++n)
                for (const render::TextureStorage* t : frame.draws[scene.firstDraw + n].state.textures)
                    if (t && t->desc.target && has(auxWritten, t))
                        return "a scene before the reflections samples one of their targets";
        }
        bool prev = false;
        for (uint32_t i = from; i < to; ++i)
        {
            const render::Scene& scene = frame.scenes[i];
            for (uint32_t n = 0; n < scene.drawCount; ++n)
                for (const render::TextureStorage* t : frame.draws[scene.firstDraw + n].state.textures)
                    if (t && t->desc.target)
                    {
                        if (has(mainWritten, t))
                        {
                            const Texture* tx = static_cast<const Texture*>(t);
                            if (!(allowBalanced && t != slot.offscreen && tx->versioned.load(std::memory_order_relaxed)))
                                return "a reflection samples a target the main view writes";
                            // aux samples frame - 3 via mainOwned (already complete after waitMain(frame - 3)).
                            continue;
                        }
                        prev = prev || has(prevMainWritten, t);
                    }
        }
        for (const void* t : auxWritten)
        {
            if (has(mainWritten, t))
                return "a reflection target is also written by the main view";
            prev = prev || has(prevMainWritten, t);
        }
        for (const void* d : auxDepths)
        {
            bool independent = false;
            if (allowBalanced)
            {
                independent = true;
                for (uint32_t i = 0; i < frame.sceneCount; ++i)
                {
                    if (depthOf(frame.scenes[i]) == d && !frame.scenes[i].depthCleared)
                    {
                        independent = false;
                        break;
                    }
                }
            }
            if (has(mainDepths, d) && !independent)
                return "a reflection shares a depth buffer with the main view";
            if (!independent)
                prev = prev || has(prevMainDepths, d);
        }
        *prevOut = prev;
        return nullptr;
    };

    uint32_t mid = origLead;
    uint32_t drawsA = 0, drawsB = 0, origMax = 0, maxA = 0, maxB = 0, bestMax = 0;
    bool haveBalancedSplit = false;
    if (pipeBalance && origSplit > origLead + 1)
    {
        const void* firstTarget = frame.scenes[origLead].target.color;
        mid = origLead + 1;
        while (mid < origSplit && frame.scenes[mid].target.color == firstTarget)
            ++mid;
        if (mid < origSplit)
        {
            for (uint32_t i = origLead; i < mid; ++i)
                drawsA += frame.scenes[i].drawCount;
            for (uint32_t i = mid; i < origSplit; ++i)
                drawsB += frame.scenes[i].drawCount;
            const uint32_t allAux = drawsA + drawsB;
            const uint32_t total = frame.drawCount;
            origMax = std::max(allAux, total > allAux ? total - allAux : 0u);
            maxA = std::max(drawsA, total > drawsA ? total - drawsA : 0u);
            maxB = std::max(drawsB, total > drawsB ? total - drawsB : 0u);
            bestMax = std::min(maxA, maxB);
            haveBalancedSplit = true;
            if (bestMax + 40 < origMax)
            {
                ++pipeOverCount;
                pipeUnderCount = 0;
                if (pipeOverCount >= 3)
                    pipeDropHeavy = true;
            }
            else if (bestMax + 10 >= origMax)
            {
                ++pipeUnderCount;
                pipeOverCount = 0;
                if (pipeUnderCount >= 15)
                {
                    pipeDropHeavy = false;
                    pipeBalChoice = 0;
                }
            }
            else
            {
                pipeOverCount = pipeUnderCount = 0;
            }
        }
    }

    uint32_t lead = origLead, split = origSplit;
    const char* reason = split ? nullptr : "no leading reflection scene";
    bool previous = false;
    bool didBalance = false;
    if (pipeBalance && pipeDropHeavy && haveBalancedSplit && bestMax < origMax)
    {
        bool preferB;
        if (pipeBalChoice == 1)
            preferB = !(maxA + 25 < maxB);
        else if (pipeBalChoice == 2)
            preferB = (maxB + 25 < maxA);
        else
            preferB = (maxB <= maxA);
        const uint32_t cands[2][2] = {
            { preferB ? mid : origLead, preferB ? origSplit : mid },
            { preferB ? origLead : mid, preferB ? mid : origSplit },
        };
        const uint32_t candMax[2] = { preferB ? maxB : maxA, preferB ? maxA : maxB };
        const char* candReasons[2] = { nullptr, nullptr };
        for (int c = 0; c < 2; ++c)
        {
            if (candMax[c] >= origMax)
            {
                candReasons[c] = "worse than keeping both on aux";
                continue;
            }
            bool candPrev = false;
            candReasons[c] = checkSplit(cands[c][0], cands[c][1], true, &candPrev);
            if (!candReasons[c])
            {
                lead = cands[c][0];
                split = cands[c][1];
                previous = candPrev;
                didBalance = true;
                pipeBalChoice = (cands[c][0] == mid) ? 1 : 2;
                break;
            }
        }
        static bool s_loggedBalanceReject = false;
        if (!didBalance && !s_loggedBalanceReject)
        {
            s_loggedBalanceReject = true;
            logInfo("gles: pipeBalance rejected (orig %u..%u mid %u draws %u/%u total %u): cand0='%s', cand1='%s'",
                    unsigned(origLead), unsigned(origSplit), unsigned(mid), unsigned(drawsA), unsigned(drawsB),
                    unsigned(frame.drawCount), candReasons[0] ? candReasons[0] : "ok",
                    candReasons[1] ? candReasons[1] : "ok");
        }
    }
    if (!didBalance && split)
        reason = checkSplit(origLead, origSplit, false, &previous);
    else if (!split)
        collect(0, 0);
    if (didBalance && statsOn)
        ++auxStats.balanced;
    if (reason)
    {
        if (statsOn && split && (++auxStats.fallbacks % 120) == 1)
            logInfo("gles: frame %u drawn by the main context: %s", unsigned(frame.index), reason);
        lead = split = 0;
        collect(0, 0);
    }
    else
    {
        *newVersions = previous;
    }
    if (split == 0)
        for (const void* t : mainWritten)
            if (t != slot.offscreen && static_cast<const Texture*>(t)->versioned.load(std::memory_order_relaxed))
                *mainWritesVersioned = true;
    for (const void* t : auxWritten)
    {
        Texture* texture = const_cast<Texture*>(static_cast<const Texture*>(t));
        if (!texture->versioned.load(std::memory_order_relaxed))
        {
            makeVersioned(texture, frame.index);
            *newVersions = true;
        }
    }
    for (const void* t : auxWritten)
        const_cast<Texture*>(static_cast<const Texture*>(t))->mainOwned.store(false, std::memory_order_relaxed);
    for (const void* t : mainWritten)
        if (t != slot.offscreen && static_cast<const Texture*>(t)->versioned.load(std::memory_order_relaxed))
            const_cast<Texture*>(static_cast<const Texture*>(t))->mainOwned.store(true, std::memory_order_relaxed);
    prevMainWritten.swap(mainWritten);
    prevMainDepths.swap(mainDepths);
    *leadOut = lead;
    return split;
}

// The second context: an EGL context sharing the main one's objects, current on its own thread without a window
// (surfaceless, else a 1x1 pbuffer). EGL comes from the library SDL loaded.
namespace
{

struct Egl
{
    EGLDisplay (*GetCurrentDisplay)();
    EGLContext (*GetCurrentContext)();
    EGLBoolean (*QueryContext)(EGLDisplay, EGLContext, EGLint, EGLint*);
    EGLBoolean (*ChooseConfig)(EGLDisplay, const EGLint*, EGLConfig*, EGLint, EGLint*);
    EGLContext (*CreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint*);
    EGLBoolean (*DestroyContext)(EGLDisplay, EGLContext);
    EGLBoolean (*MakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
    const char* (*QueryString)(EGLDisplay, EGLint);
    EGLSurface (*CreatePbufferSurface)(EGLDisplay, EGLConfig, const EGLint*);
    EGLBoolean (*DestroySurface)(EGLDisplay, EGLSurface);
    EGLint (*GetError)();
} s_egl;

bool loadEgl()
{
    auto tryLoad = [](void* lib) -> bool {
        auto resolve = [lib](const char* symbol) -> void* {
            return lib ? dlsym(lib, symbol) : SDL_GL_GetProcAddress(symbol);
        };
#define NFSU_EGL(field, symbol) s_egl.field = reinterpret_cast<decltype(s_egl.field)>(resolve(symbol)); \
                                if (!s_egl.field) return false;
        NFSU_EGL(GetCurrentDisplay, "eglGetCurrentDisplay")
        NFSU_EGL(GetCurrentContext, "eglGetCurrentContext")
        NFSU_EGL(QueryContext, "eglQueryContext")
        NFSU_EGL(ChooseConfig, "eglChooseConfig")
        NFSU_EGL(CreateContext, "eglCreateContext")
        NFSU_EGL(DestroyContext, "eglDestroyContext")
        NFSU_EGL(MakeCurrent, "eglMakeCurrent")
        NFSU_EGL(QueryString, "eglQueryString")
        NFSU_EGL(CreatePbufferSurface, "eglCreatePbufferSurface")
        NFSU_EGL(DestroySurface, "eglDestroySurface")
        NFSU_EGL(GetError, "eglGetError")
#undef NFSU_EGL
        return s_egl.GetCurrentDisplay() != EGL_NO_DISPLAY && s_egl.GetCurrentContext() != EGL_NO_CONTEXT;
    };
    if (tryLoad(nullptr))
        return true;
    const char* envDriver = getenv("SDL_VIDEO_EGL_DRIVER");
    const char* candidates[] = { envDriver, "libEGL.so", "libMali.so", "libmali.so", "libEGL.so.1" };
    for (const char* name : candidates)
    {
        if (!name || !*name)
            continue;
        if (void* lib = dlopen(name, RTLD_NOW | RTLD_GLOBAL))
            if (tryLoad(lib))
                return true;
    }
    return false;
}

}

// Main thread, its context current: creates the second context.
bool Device::Impl::initAux()
{
    if (!loadEgl())
    {
        logError("gles: no EGL library for a second context");
        return false;
    }
    EGLDisplay display = s_egl.GetCurrentDisplay();
    EGLContext share = s_egl.GetCurrentContext();
    EGLint id = 0, count = 0;
    EGLConfig config = nullptr;
    if (display == EGL_NO_DISPLAY || share == EGL_NO_CONTEXT || !s_egl.QueryContext(display, share, EGL_CONFIG_ID, &id))
    {
        logError("gles: the main context is not an EGL context");
        return false;
    }
    const EGLint configAttributes[] = { EGL_CONFIG_ID, id, EGL_NONE };
    if (!s_egl.ChooseConfig(display, configAttributes, &config, 1, &count) || count < 1)
    {
        logError("gles: EGL config %d not found: 0x%x", id, s_egl.GetError());
        return false;
    }
    for (EGLint version : { 3, 2 })
    {
        const EGLint attributes[] = { EGL_CONTEXT_CLIENT_VERSION, version, EGL_NONE };
        eglAux = s_egl.CreateContext(display, config, share, attributes);
        if (eglAux != EGL_NO_CONTEXT)
            break;
    }
    if (eglAux == EGL_NO_CONTEXT)
    {
        eglAux = nullptr;
        logError("gles: second EGL context: 0x%x", s_egl.GetError());
        return false;
    }
    const char* extensions = s_egl.QueryString(display, EGL_EXTENSIONS);
    if (!extensions || !strstr(extensions, "EGL_KHR_surfaceless_context"))
    {
        const EGLint size[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
        eglAuxSurface = s_egl.CreatePbufferSurface(display, config, size);
        if (eglAuxSurface == EGL_NO_SURFACE)
        {
            logError("gles: no surfaceless contexts and no pbuffer: 0x%x", s_egl.GetError());
            s_egl.DestroyContext(display, eglAux);
            eglAux = nullptr;
            return false;
        }
    }
    eglDisplay = display;
    return true;
}

void Device::Impl::shutdownAux()
{
    Ctx& c = cx();
    for (auto& p : c.programs)
        if (p.second.id)
            gl.DeleteProgram(p.second.id);
    for (auto& f : c.fragmentShaders)
        if (f.second)
            gl.DeleteShader(f.second);
    for (Framebuffer& f : c.framebuffers)
    {
        gl.DeleteFramebuffers(1, &f.id);
        if (f.ownDepth)
            gl.DeleteRenderbuffers(1, &f.ownDepth);
    }
    for (const auto& v : c.vaos)
        gl.DeleteVertexArrays(1, &v.second);
    c.vaos.clear();
    for (GLuint& sm : c.samplerObjects)
        if (sm)
        {
            gl.DeleteSamplers(1, &sm);
            sm = 0;
        }
    c.lastProgram = nullptr;
    c.lastProgramKey = ~0u;
    if (c.copyFramebuffers[0])
        gl.DeleteFramebuffers(2, c.copyFramebuffers);
    s_egl.MakeCurrent(eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (eglAuxSurface)
        s_egl.DestroySurface(eglDisplay, eglAuxSurface);
    s_egl.DestroyContext(eglDisplay, eglAux);
}

int Device::Impl::auxEntry(void* self)
{
    if (perf::enabled())
        perf::trackThread("render2");
    static_cast<Impl*>(self)->auxRun();
    return 0;
}

// Until the other context's fence has signalled, on the CPU. The Mali blob's glWaitSync spins on the CPU and, between
// two contexts, stalled for ~9 s at a time on the RG34XX; with CPU waits neither context's GPU work waits for the
// other's. Waits over a second are logged.
void Device::Impl::waitFence(GLsync fence, const char* what, uint32_t frame)
{
    const uint64_t start = ticksUs();
    bool logged = false;
    while (true)
    {
        // The other context flushed after its fence; nothing of this one's needs flushing.
        const GLenum result = gl.ClientWaitSync(fence, 0, 50ull * 1000 * 1000);
        if (result == AlreadySignaled || result == ConditionSatisfied)
            break;
        if (result != TimeoutExpired)
        {
            logError("gles: waiting for the %s's fence (frame %u) failed: 0x%04x", what, unsigned(frame),
                     unsigned(result));
            break;
        }
        if (!__atomic_load_n(&running, __ATOMIC_RELAXED))
            break;
        if (!logged && ticksUs() - start > 1000000)
        {
            logError("gles: still waiting for the %s's fence (frame %u) after 1 s", what, unsigned(frame));
            logged = true;
        }
    }
    if (logged)
        logError("gles: the %s's fence (frame %u) signalled after %.1f s", what, unsigned(frame),
                 (ticksUs() - start) / 1e6);
}

void Device::Impl::consumeAuxFence()
{
    if (!pendingAuxFence)
        return;
    const uint64_t w0 = (statsOn || hitchOn) ? ticksUs() : 0;
    waitFence(pendingAuxFence, "second context", pendingAuxFrame);
    const uint64_t wUs = (statsOn || hitchOn) ? ticksUs() - w0 : 0;
    if (statsOn)
        cx().stats.waitAuxUs += wUs;
    if (hitchOn)
        hitchWaitUs += wUs;
    gl.DeleteSync(pendingAuxFence);
    pendingAuxFence = nullptr;
    for (GLuint& name : cx().state.textures)
        name = ~0u;
    for (const Texture*& t : cx().lastBoundTex)
        t = nullptr;
}

// Second context: until the main context has drawn a frame, and its draws on the GPU.
// With NFSU_GLES_LOCK the test lock (gate) is released for the wait for the main thread and taken again for the
// fence wait: on llvmpipe that flushes this context.
void Device::Impl::waitMain(uint32_t frame, std::unique_lock<std::mutex>& gate)
{
    if (!frame)
        return;
    GLsync fence = nullptr;
    const bool gated = gate.owns_lock();
    if (gated)
        gate.unlock();
    {
        LockGuard guard(lock);
        while (running && mainFinished < frame)
            mainDone.wait();
        fence = mainFences[frame % Slots];
    }
    if (gated)
        gate.lock();
    if (fence)
        waitFence(fence, "main context", frame);
}

// Second context's loop: per frame the resolve, the uploads, the reflection scenes, then the frame goes to the main
// context with a fence after them. A version a frame writes was last read by the frame two before (same parity):
// that frame's main draws are waited for first.
void Device::Impl::auxRun()
{
    if (!s_egl.MakeCurrent(eglDisplay, eglAuxSurface ? eglAuxSurface : EGL_NO_SURFACE,
                           eglAuxSurface ? eglAuxSurface : EGL_NO_SURFACE, eglAux))
    {
        logError("gles: the second context cannot be made current: 0x%x", s_egl.GetError());
        return;
    }
    current = &auxCtx;
    gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
    gl.Disable(GL_DITHER);
    gl.Disable(GL_SCISSOR_TEST);
    gl.Disable(GL_STENCIL_TEST);
    logInfo("gles: second context running");
    bool auxIdleBackoff = false;
    while (true)
    {
        render::Frame* frame = nullptr;
        bool auxIdle = false;
        {
            LockGuard guard(lock);
            while (running && !jobCount)
            {
                if (early && earlyCount.load(std::memory_order_relaxed) && !auxIdleBackoff)
                {
                    auxIdle = true;
                    break;
                }
                if (early)
                {
                    auxWake.waitFor(20);
                    auxIdleBackoff = false;
                }
                else
                {
                    auxWake.wait();
                }
            }
            if (!running)
                break;
            if (!auxIdle)
            {
                auxIdleBackoff = false;
                frame = jobs[jobFirst];
                jobFirst = (jobFirst + 1) % Slots;
                --jobCount;
            }
        }
        if (auxIdle)
        {
            std::unique_lock<std::mutex> gate(glTestMutex, std::defer_lock);
            if (glTestLock)
                gate.lock();
            const uint32_t done = earlyWork(ticksUs() + 10000, true);
            {
                std::lock_guard<std::mutex> guard(earlyMutex);
                ++earlyStats.idleRounds;
            }
            auxIdleBackoff = done == 0;
            continue;
        }
        const uint64_t wallStart = ticksUs();
        const uint64_t start = statsOn ? wallStart : 0;
        uint64_t t0 = start;
        if (pipePreResolve)
        {
            Slot& slot = slots[frame->index % Slots];
            if (!slot.preResolved.load(std::memory_order_acquire))
            {
                LockGuard guard(pipeResolveMutex);
                while (__atomic_load_n(&running, __ATOMIC_RELAXED) && !pipeResolveStop
                       && !slot.preResolved.load(std::memory_order_acquire))
                    pipeResolveDone.wait();
            }
        }
        else if (frame->resolve)
        {
            frame->resolve(*frame);
        }
        if (statsOn)
        {
            const uint64_t t1 = ticksUs();
            auxStats.resolveUs += t1 - t0;
            t0 = t1;
        }
        Garbage garbage = takeGarbage();
        std::unique_lock<std::mutex> gate(glTestMutex, std::defer_lock);
        if (glTestLock)
            gate.lock();
        purgeGarbage(garbage);
        // Objects the other context changed are seen after binding them again (GL shared objects): every frame binds
        // its textures anew.
        for (GLuint& name : cx().state.textures)
            name = ~0u;
        for (const Texture*& t : cx().lastBoundTex)
            t = nullptr;
        const uint32_t upBefore = auxUploads;
        prepareFrame(*frame);
        const bool uploaded = (auxUploads != upBefore);
        if (statsOn)
        {
            const uint64_t t1 = ticksUs();
            auxStats.prepUs += t1 - t0;
            t0 = t1;
        }
        bool mainWritesVersioned = false, newVersions = false;
        uint32_t lead = 0;
        const uint32_t split = planSplit(*frame, &lead, &mainWritesVersioned, &newVersions);
        if (statsOn)
        {
            const uint64_t t1 = ticksUs();
            auxStats.planUs += t1 - t0;
        }
        GLsync uploadFence = nullptr;
        if (split && (uploaded || newVersions) && pipeDeferWait)
        {
            uploadFence = gl.FenceSync(SyncGpuCommandsComplete, 0);
            gl.Flush();
        }
        GLsync fence = nullptr;
        if (split)
        {
            uint32_t need = frame->index > 3 ? frame->index - 3 : 0;
            need = std::max(need, waitMainFor);
            if (newVersions)
                need = std::max(need, frame->index - 1);
            const uint64_t w0 = statsOn ? ticksUs() : 0;
            waitMain(need, gate);
            const uint64_t w1 = statsOn ? ticksUs() : 0;
            if (statsOn)
                auxStats.waitMainUs += w1 - w0;
            drawScenes(*frame, lead, split);
            if (statsOn)
                auxStats.drawScenesUs += ticksUs() - w1;
        }
        // The uploads, and the reflections when drawn, before the main context's draws of the frame.
        const uint64_t fl0 = statsOn ? ticksUs() : 0;
        fence = gl.FenceSync(SyncGpuCommandsComplete, 0);
        gl.Flush();
        if (statsOn)
            auxStats.flushUs += ticksUs() - fl0;
        if (gate.owns_lock())
            gate.unlock();
        waitMainFor = mainWritesVersioned ? frame->index : 0;
        if (statsOn)
        {
            ++auxStats.frames;
            auxStats.pipelined += split ? 1 : 0;
            auxStats.scenes += split - lead;
            for (uint32_t i = lead; i < split; ++i)
                auxStats.draws += frame->scenes[i].drawCount;
            auxStats.us += ticksUs() - start;
            if (auxStats.frames == 120)
            {
                const double n = auxStats.frames;
                logInfo("gles: second context per frame: %.1f ms (res %.1f prep %.1f plan %.1f waitM %.1f copy %.1f "
                        "draws %.1f [%.1fus call] flush %.1f), %.0f draws in %.1f scenes; %u of %u frames had reflections drawn here (balanced %u/%u)",
                        auxStats.us / n / 1000.0, auxStats.resolveUs / n / 1000.0, auxStats.prepUs / n / 1000.0,
                        auxStats.planUs / n / 1000.0, auxStats.waitMainUs / n / 1000.0,
                        auxStats.copyTexUs / n / 1000.0, auxStats.drawScenesUs / n / 1000.0,
                        auxCtx.stats.draws ? auxCtx.stats.drawCallUs / double(auxCtx.stats.draws) : 0.0,
                        auxStats.flushUs / n / 1000.0, auxStats.draws / n, auxStats.scenes / n,
                        unsigned(auxStats.pipelined), unsigned(auxStats.frames),
                        unsigned(auxStats.balanced), unsigned(auxStats.frames));
                auxStats = {};
                auxCtx.stats = Stats();
            }
        }
        {
            LockGuard guard(lock);
            Handoff& h = handoff[(handoffFirst + handoffCount) % Slots];
            h.frame = frame;
            h.lead = lead;
            h.split = split;
            h.uploadFence = uploadFence;
            h.fence = fence;
            h.textures = std::move(garbage.textures);
            h.renderbuffers = std::move(garbage.renderbuffers);
            h.buffers = std::move(garbage.buffers);
            ++handoffCount;
            wake.signal();
        }
        if (early && earlyCount.load(std::memory_order_relaxed) && (ticksUs() - wallStart) < 22000)
        {
            std::unique_lock<std::mutex> drainGate(glTestMutex, std::defer_lock);
            if (glTestLock)
                drainGate.lock();
            earlyWork(ticksUs() + 2000, false);
        }
    }
    shutdownAux();
}

// Shows a texture (rows top first) in the window rectangle of a width x height image, black around it, through the
// gamma table; u1, v1: the image's extent in the texture.
void Device::Impl::present(GLuint texture, uint32_t width, uint32_t height, float u1, float v1)
{
    const uint32_t displayW = displayWidth(), displayH = displayHeight();
    if (presentQueue && composing < 0)
    {
        const uint32_t waited = acquireImage();
        if (hitchOn)
            perf::renderPart(perf::RenderSwap, waited);
    }
    bindFramebuffer(windowFbo);
    setViewport(0, 0, GLint(displayW), GLint(displayH));
    cx().lastDrawViewport = 0xffff;
    setColorMask(0xf);
    setDepth(false, false, GL_ALWAYS);
    setBlend(false, GL_ONE, GL_ZERO, GL_ONE, GL_ZERO);
    setCull(1);
    gl.ClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    gl.Clear(GL_COLOR_BUFFER_BIT);
    lastTexture = texture;
    lastWidth = width;
    lastHeight = height;
    lastU1 = u1;
    lastV1 = v1;
    if (!texture || !width || !height)
        return;
    const Rect box = Device::windowRect(width, height);
    setViewport(box.x0, GLint(displayH) - box.y1, box.x1 - box.x0, box.y1 - box.y0);
    useProgram(blitProgram);
    uint32_t bits = gammaBits.load();
    float gamma;
    memcpy(&gamma, &bits, sizeof(gamma));
    gl.Uniform1f(blitGamma, gamma > 0.0f ? 1.0f / gamma : 1.0f);
    bindTexture(0, GL_TEXTURE_2D, texture, true);
    if (pipeline)
        bindSampler(0, 0);
    // Top of the screen (y = 1) reads row 0.
    const float quad[16] = { -1.0f, -1.0f, 0.0f, v1,   1.0f, -1.0f, u1, v1,
                             -1.0f,  1.0f, 0.0f, 0.0f, 1.0f,  1.0f, u1, 0.0f };
    bindVao(0);
    bindArray(0);
    setArrays(3);
    cx().inputs[0] = cx().inputs[1] = Input{};
    gl.VertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, quad);
    gl.VertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, quad + 2);
    gl.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void Device::Impl::presentLayer(const Present& image)
{
    if (!image.area.empty() && image.width && image.height)
    {
        Rect stale;
        {
            LwLockGuard guard(layerLock);
            stale = layerStale;
            layerStale = Rect{};
            if (!stale.empty())
            {
                const int y0 = stale.y0, y1 = std::min(stale.y1, int(image.height));
                bindTexture(0, GL_TEXTURE_2D, layerTexture, true);
                if (y1 > y0)
                    gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, y0, WindowStride, y1 - y0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5,
                                     &layerMaster[size_t(y0) * WindowStride]);
            }
        }
        present(layerTexture, image.width, image.height, float(image.width) / float(WindowStride),
                float(image.height) / float(MaxWindowHeight));
    }
    else
    {
        present(0, 0, 0, 0.0f, 0.0f);
    }
}

// The on-screen keyboard over the display, at the bottom centre, as large as fits a whole multiple of its size in
// 90% of the width and half the height.
void Device::Impl::drawKeyboard()
{
    uint32_t width = 0, height = 0, version = 0;
    if (!ime::image(imeVersion, imePixels, &width, &height, &version))
        return;
    if (!imeTexture)
    {
        gl.GenTextures(1, &imeTexture);
        bindTexture(0, GL_TEXTURE_2D, imeTexture, true);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    bindTexture(0, GL_TEXTURE_2D, imeTexture, true);
    if (pipeline)
        bindSampler(0, 0);
    if (version != imeVersion && imePixels.size() >= size_t(width) * height)
    {
        if (width != imeWidth || height != imeHeight)
            gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, GLsizei(width), GLsizei(height), 0, GL_RGBA, GL_UNSIGNED_BYTE,
                          imePixels.data());
        else
            gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, GLsizei(width), GLsizei(height), GL_RGBA, GL_UNSIGNED_BYTE,
                             imePixels.data());
        imeVersion = version;
        imeWidth = width;
        imeHeight = height;
    }
    const uint32_t displayW = displayWidth(), displayH = displayHeight();
    uint32_t scale = std::min(displayW * 9 / 10 / width, displayH / 2 / height);
    scale = scale ? scale : 1;
    const GLint w = GLint(width * scale), h = GLint(height * scale);
    bindFramebuffer(windowFbo);
    setViewport((GLint(displayW) - w) / 2, GLint(displayH) / 40, w, h);
    setColorMask(0xf);
    setDepth(false, false, GL_ALWAYS);
    setCull(1);
    setBlend(true, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    useProgram(overlayProgram);
    const float quad[16] = { -1.0f, -1.0f, 0.0f, 1.0f,   1.0f, -1.0f, 1.0f, 1.0f,
                             -1.0f,  1.0f, 0.0f, 0.0f,   1.0f,  1.0f, 1.0f, 0.0f };
    bindVao(0);
    bindArray(0);
    setArrays(3);
    cx().inputs[0] = cx().inputs[1] = Input{};
    gl.VertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, quad);
    gl.VertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, quad + 2);
    gl.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

namespace
{

uint32_t crc32(const uint8_t* data, size_t size, uint32_t crc = 0)
{
    static uint32_t table[256];
    if (!table[1])
        for (uint32_t i = 0; i < 256; ++i)
        {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    crc = ~crc;
    for (size_t i = 0; i < size; ++i)
        crc = table[(crc ^ data[i]) & 0xff] ^ (crc >> 8);
    return ~crc;
}

void put32(std::vector<uint8_t>& out, uint32_t v)
{
    const uint8_t b[4] = { uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v) };
    out.insert(out.end(), b, b + 4);
}

void chunk(std::vector<uint8_t>& out, const char* type, const std::vector<uint8_t>& data)
{
    put32(out, uint32_t(data.size()));
    const size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    put32(out, crc32(out.data() + start, out.size() - start));
}

// An RGB PNG of RGBA rows top first; deflate in stored blocks (no compression library needed).
bool writePng(const char* path, const uint8_t* rgba, uint32_t width, uint32_t height)
{
    std::vector<uint8_t> raw;
    raw.reserve(size_t(height) * (width * 3 + 1));
    for (uint32_t y = 0; y < height; ++y)
    {
        raw.push_back(0);
        const uint8_t* row = rgba + size_t(y) * width * 4;
        for (uint32_t x = 0; x < width; ++x)
            raw.insert(raw.end(), row + x * 4, row + x * 4 + 3);
    }
    std::vector<uint8_t> z = { 0x78, 0x01 };
    size_t at = 0;
    for (;;)
    {
        const size_t n = std::min<size_t>(65535, raw.size() - at);
        const bool last = at + n == raw.size();
        z.push_back(last ? 1 : 0);
        z.push_back(uint8_t(n));
        z.push_back(uint8_t(n >> 8));
        z.push_back(uint8_t(~n));
        z.push_back(uint8_t(~n >> 8));
        z.insert(z.end(), raw.begin() + long(at), raw.begin() + long(at + n));
        at += n;
        if (last)
            break;
    }
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw)
    {
        a = (a + c) % 65521;
        b = (b + a) % 65521;
    }
    put32(z, b << 16 | a);
    std::vector<uint8_t> out = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    std::vector<uint8_t> header;
    put32(header, width);
    put32(header, height);
    header.insert(header.end(), { 8, 2, 0, 0, 0 });
    chunk(out, "IHDR", header);
    chunk(out, "IDAT", z);
    chunk(out, "IEND", {});
    FILE* f = fopen(path, "wb");
    if (!f)
        return false;
    const bool ok = fwrite(out.data(), 1, out.size(), f) == out.size();
    return fclose(f) == 0 && ok;
}

}

// NFSU_SHOT_DIR and NFSU_SHOT_EVERY=N (smoke tests): every Nth image shown is read back from the display right before
// the swap and written to NFSU_SHOT_DIR/shot_<image>.png.
void Device::Impl::screenshot()
{
    static const char* dir = getenv("NFSU_SHOT_DIR");
    static const uint32_t every = [] {
        const char* v = getenv("NFSU_SHOT_EVERY");
        return v ? uint32_t(strtoul(v, nullptr, 10)) : 0u;
    }();
    static uint32_t images = 0;
    ++images;
    if (!dir || !every || images % every)
        return;
    const uint32_t w = displayWidth(), h = displayHeight();
    std::vector<uint8_t> pixels(size_t(w) * h * 4), flipped(pixels.size());
    bindFramebuffer(windowFbo);
    gl.PixelStorei(GL_PACK_ALIGNMENT, 1);
    gl.ReadPixels(0, 0, GLsizei(w), GLsizei(h), GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    for (uint32_t y = 0; y < h; ++y)
        memcpy(&flipped[size_t(y) * w * 4], &pixels[size_t(h - 1 - y) * w * 4], size_t(w) * 4);
    char path[512];
    snprintf(path, sizeof(path), "%s/shot_%06u.png", dir, images);
    if (writePng(path, flipped.data(), w, h))
        logInfo("gles: screenshot %s (frame %u)", path, cx().drawIndex);
}

// The game's frames per second and their average time in the top left corner, updated twice a second, at twice the
// font's size on a 640-wide display (larger displays scale it up).
void Device::Impl::drawFps(bool gameFrame)
{
    const uint32_t now = uint32_t(SDL_GetTicks());
    if (gameFrame)
        ++fpsFrames;
    if (!fpsSince)
        fpsSince = now;
    if (!fpsOn.load(std::memory_order_relaxed))
    {
        fpsFrames = 0;
        fpsSince = now;
        return;
    }
    const int Width = 96, Height = 11;
    if (now - fpsSince >= 500 || fpsPixels.empty())
    {
        const uint32_t elapsed = now - fpsSince;
        const float fps = elapsed ? float(fpsFrames) * 1000.0f / float(elapsed) : 0.0f;
        char text[32];
        if (fpsFrames)
            snprintf(text, sizeof(text), "%4.1f FPS %4.1f MS", fps, float(elapsed) / float(fpsFrames));
        else
            snprintf(text, sizeof(text), " -- FPS");
        fpsPixels.assign(size_t(Width) * Height, 0xA0000000u);
        const float goal = float(targetFps.load(std::memory_order_relaxed));
        const uint32_t color = fps >= goal - std::max(0.5f, goal * 0.05f) ? 0xFF60FF60u
                             : fps >= goal * 0.65f ? 0xFF40E0FFu : 0xFF6060FFu;
        ime::drawText(fpsPixels.data(), Width, Height, 2, 2, text, 1, color);
        fpsFrames = 0;
        fpsSince = now;
        fpsDirty = true;
    }
    if (!fpsTexture)
    {
        gl.GenTextures(1, &fpsTexture);
        bindTexture(0, GL_TEXTURE_2D, fpsTexture, true);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, Width, Height, 0, GL_RGBA, GL_UNSIGNED_BYTE, fpsPixels.data());
        fpsDirty = false;
    }
    bindTexture(0, GL_TEXTURE_2D, fpsTexture, true);
    if (pipeline)
        bindSampler(0, 0);
    if (fpsDirty)
    {
        gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, Width, Height, GL_RGBA, GL_UNSIGNED_BYTE, fpsPixels.data());
        fpsDirty = false;
    }
    const uint32_t displayW = displayWidth(), displayH = displayHeight();
    const int scale = std::max(2, int(displayW / 320));
    bindFramebuffer(windowFbo);
    setViewport(4, GLint(displayH) - 4 - Height * scale, Width * scale, Height * scale);
    setColorMask(0xf);
    setDepth(false, false, GL_ALWAYS);
    setCull(1);
    setBlend(true, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    useProgram(overlayProgram);
    const float quad[16] = { -1.0f, -1.0f, 0.0f, 1.0f,   1.0f, -1.0f, 1.0f, 1.0f,
                             -1.0f,  1.0f, 0.0f, 0.0f,   1.0f,  1.0f, 1.0f, 0.0f };
    bindVao(0);
    bindArray(0);
    setArrays(3);
    cx().inputs[0] = cx().inputs[1] = Input{};
    gl.VertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, quad);
    gl.VertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, quad + 2);
    gl.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

// ---- Render thread and presenter: gles_present_queue -------------------------------------------------------------

// Render thread, after initGl: a second context for the presenter, the render context moved off the window, the
// presenter started on the window. False, with the render context on the window again, when a step fails.
bool Device::Impl::startPresenter()
{
    if (!es3 || !gl.FenceSync || !gl.ClientWaitSync || !gl.DeleteSync || !loadEgl())
    {
        logInfo("gles: gles_present_queue needs ES 3 fences and EGL: off");
        return false;
    }
    EGLDisplay display = s_egl.GetCurrentDisplay();
    EGLContext renderContext = s_egl.GetCurrentContext();
    EGLint id = 0, count = 0;
    EGLConfig config = nullptr;
    if (display == EGL_NO_DISPLAY || renderContext == EGL_NO_CONTEXT
        || !s_egl.QueryContext(display, renderContext, EGL_CONFIG_ID, &id))
    {
        logInfo("gles: gles_present_queue: the context is not an EGL context: off");
        return false;
    }
    const EGLint attributes[] = { EGL_CONFIG_ID, id, EGL_NONE };
    if (!s_egl.ChooseConfig(display, attributes, &config, 1, &count) || count < 1)
    {
        logInfo("gles: gles_present_queue: EGL config %d not found: off", id);
        return false;
    }
    SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 1);
    presenterContext = SDL_GL_CreateContext(window);
    SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 0);
    SDL_GL_MakeCurrent(window, context);
    if (!presenterContext)
    {
        logInfo("gles: gles_present_queue: no second context (%s): off", SDL_GetError());
        return false;
    }
    // The render context leaves the window: surfaceless, or a 1x1 pbuffer.
    const char* extensions = s_egl.QueryString(display, EGL_EXTENSIONS);
    bool moved = false;
    if (extensions && strstr(extensions, "EGL_KHR_surfaceless_context"))
        moved = s_egl.MakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, renderContext) == EGL_TRUE;
    if (!moved)
    {
        const EGLint size[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
        renderSurface = s_egl.CreatePbufferSurface(display, config, size);
        moved = renderSurface != EGL_NO_SURFACE
             && s_egl.MakeCurrent(display, renderSurface, renderSurface, renderContext) == EGL_TRUE;
    }
    if (!moved)
    {
        logInfo("gles: gles_present_queue: the render context cannot leave the window (0x%x): off", s_egl.GetError());
        if (renderSurface)
            s_egl.DestroySurface(display, renderSurface);
        renderSurface = nullptr;
        SDL_GL_MakeCurrent(window, context);
        SDL_GL_DeleteContext(presenterContext);
        presenterContext = nullptr;
        return false;
    }
    eglDisplay = display;
    // The display images, the window's size and format.
    const uint32_t w = displayWidth(), h = displayHeight();
    for (uint32_t i = 0; i < presentImageCount; ++i)
    {
        DisplayImage& d = displayImages[i];
        gl.GenTextures(1, &d.texture);
        gl.BindTexture(GL_TEXTURE_2D, d.texture);
        gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGB, GLsizei(w), GLsizei(h), 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, nullptr);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        gl.GenFramebuffers(1, &d.fbo);
        gl.BindFramebuffer(GL_FRAMEBUFFER, d.fbo);
        gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, d.texture, 0);
        const GLenum status = gl.CheckFramebufferStatus(GL_FRAMEBUFFER);
        if (status != GL_FRAMEBUFFER_COMPLETE)
            logError("gles: display image %u incomplete: 0x%04x", unsigned(i), status);
        displayFree.push_back(i);
    }
    gl.BindTexture(GL_TEXTURE_2D, 0);
    gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
    forgetState(cx());
    gl.Finish();
    const int presMask = Config::getBool("gles_presenter_unpinned", true)
                       ? (Thread::Cpu0 | Thread::Cpu1 | Thread::Cpu2 | Thread::Cpu3)
                       : cores::mask(cores::Helper);
    const int presPrio = Config::getBool("linux_thread_nice", true) ? 0 : Thread::PriorityHigh;
    presenterThread = new Thread("present", &Impl::presenterEntry, this, presPrio, 256 * 1024, presMask);
    presenterThread->start();
    std::unique_lock<std::mutex> guard(queueMutex);
    queueFree.wait(guard, [this] { return presenterStarted != 0; });
    if (presenterStarted < 0)
    {
        guard.unlock();
        stopPresenter();
        logInfo("gles: gles_present_queue: the presenter cannot take the window: off");
        return false;
    }
    logInfo("gles: gles_present_queue on: %u display images, a presenter thread swaps (%s)", unsigned(presentImageCount),
            renderSurface ? "render context on a pbuffer" : "render context surfaceless");
    return true;
}

// Render thread: the presenter stopped and its objects gone; the render context back on the window.
void Device::Impl::stopPresenter()
{
    if (presenterThread)
    {
        {
            std::lock_guard<std::mutex> guard(queueMutex);
            presenterStop = true;
        }
        queueReady.notify_all();
        presenterThread->join();
        delete presenterThread;
        presenterThread = nullptr;
    }
    for (DisplayImage& d : displayImages)
    {
        if (d.shown)
            gl.DeleteSync(d.shown);
        if (d.fbo)
            gl.DeleteFramebuffers(1, &d.fbo);
        if (d.texture)
            gl.DeleteTextures(1, &d.texture);
        d = DisplayImage();
    }
    for (const Queued& q : displayQueue)
        if (q.fence)
            gl.DeleteSync(q.fence);
    displayQueue.clear();
    displayFree.clear();
    composing = -1;
    windowFbo = 0;
    presentQueue = false;
    if (presenterContext)
    {
        SDL_GL_DeleteContext(presenterContext);
        presenterContext = nullptr;
    }
    // The window back to the render context. SDL still records the window and context as current here, so it is told
    // "none" first (which releases the pbuffer), then given them again.
    SDL_GL_MakeCurrent(window, nullptr);
    if (renderSurface)
    {
        s_egl.DestroySurface(eglDisplay, renderSurface);
        renderSurface = nullptr;
    }
    SDL_GL_MakeCurrent(window, context);
}

int Device::Impl::presenterEntry(void* self)
{
    if (perf::enabled())
        perf::trackThread("present");
    static_cast<Impl*>(self)->presenterRun();
    return 0;
}

// Presenter: each queued image, after its fence, drawn to the window and swapped at its interval.
void Device::Impl::presenterRun()
{
#ifdef __linux__
    if (Config::getBool("linux_thread_nice", true))
        prctl(PR_SET_TIMERSLACK, 1, 0, 0, 0);
#endif
    const bool current = SDL_GL_MakeCurrent(window, presenterContext) == 0;
    GLuint program = 0;
    if (current)
        program = link(BlitVertex, OverlayFragment, "present");
    {
        std::lock_guard<std::mutex> guard(queueMutex);
        presenterStarted = current && program ? 1 : -1;
    }
    queueFree.notify_all();
    if (!current || !program)
    {
        if (!current)
            logError("gles: presenter: SDL_GL_MakeCurrent: %s", SDL_GetError());
        if (program)
            gl.DeleteProgram(program);
        SDL_GL_MakeCurrent(window, nullptr);
        return;
    }
    const uint32_t w = displayWidth(), h = displayHeight();
    gl.Disable(GL_DITHER);
    gl.Disable(GL_SCISSOR_TEST);
    gl.Disable(GL_STENCIL_TEST);
    gl.Disable(GL_DEPTH_TEST);
    gl.Disable(GL_BLEND);
    gl.Disable(GL_CULL_FACE);
    gl.Viewport(0, 0, GLsizei(w), GLsizei(h));
    gl.UseProgram(program);
    gl.ActiveTexture(GL_TEXTURE0);
    // The image's rows from the bottom, as the window's.
    static const float quad[16] = { -1.0f, -1.0f, 0.0f, 0.0f,   1.0f, -1.0f, 1.0f, 0.0f,
                                    -1.0f,  1.0f, 0.0f, 1.0f,   1.0f,  1.0f, 1.0f, 1.0f };
    gl.EnableVertexAttribArray(0);
    gl.EnableVertexAttribArray(1);
    gl.VertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, quad);
    gl.VertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, quad + 2);
    int interval = -1;
    int actualInterval = -1;
    uint64_t lastSwapUs = 0;
    uint64_t nextSwapUs = 0;
    uint32_t lastFps = 0;
    std::unique_lock<std::mutex> gate(glTestMutex, std::defer_lock);
    while (true)
    {
        Queued q;
        size_t qDepth = 0;
        {
            std::unique_lock<std::mutex> guard(queueMutex);
            queueReady.wait(guard, [this] { return presenterStop || !displayQueue.empty(); });
            if (presenterStop)
                break;
            q = displayQueue.front();
            displayQueue.pop_front();
            qDepth = displayQueue.size();
        }
        // The render thread's draws of the image, on the CPU (as waitFence: the Mali blob's glWaitSync spins).
        const uint64_t f0 = statsOn ? ticksUs() : 0;
        for (int tries = 0; tries < 40; ++tries)
        {
            const GLenum r = gl.ClientWaitSync(q.fence, SyncFlushCommands, 50000000ull);
            if (r == AlreadySignaled || r == ConditionSatisfied || r == WaitFailed)
                break;
        }
        if (statsOn)
        {
            const uint32_t fUs = uint32_t(ticksUs() - f0);
            presenterWaitUs.fetch_add(fUs, std::memory_order_relaxed);
            uint32_t prevMax = presenterWaitMaxUs.load(std::memory_order_relaxed);
            while (fUs > prevMax && !presenterWaitMaxUs.compare_exchange_weak(prevMax, fUs, std::memory_order_relaxed))
                ;
        }
        gl.DeleteSync(q.fence);
        if (glTestLock)
            gate.lock();
        const uint32_t fps = targetFps.load(std::memory_order_relaxed);
        const int want = swapIntervalMode >= 0 ? swapIntervalMode
                       : (presentPace && (paceUs || fps > 30)) ? 0
                       : (q.vblanks >= 2 ? 2 : 1);
        if (want != interval)
        {
            int rc = SDL_GL_SetSwapInterval(want);
            if (rc != 0 && want == 2)
                rc = SDL_GL_SetSwapInterval(1);
            actualInterval = SDL_GL_GetSwapInterval();
            logInfo("gles: presenter swap interval %d (rc=%d, actual=%d)", want, rc, actualInterval);
            interval = want;
        }
        gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
        gl.BindTexture(GL_TEXTURE_2D, displayImages[q.image].texture);
        gl.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        {
            // Smoke tests (NFSU_SHOT_DIR, NFSU_SHOT_EVERY): the window as the presenter drew it, as present_<n>.png.
            static const char* dir = getenv("NFSU_SHOT_DIR");
            static const uint32_t every = getenv("NFSU_SHOT_EVERY") ? uint32_t(atoi(getenv("NFSU_SHOT_EVERY"))) : 0u;
            static uint32_t images = 0;
            if (dir && every && ++images % every == 0)
            {
                std::vector<uint8_t> pixels(size_t(w) * h * 4), flipped(pixels.size());
                gl.PixelStorei(GL_PACK_ALIGNMENT, 1);
                gl.ReadPixels(0, 0, GLsizei(w), GLsizei(h), GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
                for (uint32_t y = 0; y < h; ++y)
                    memcpy(&flipped[size_t(y) * w * 4], &pixels[size_t(h - 1 - y) * w * 4], size_t(w) * 4);
                char path[512];
                snprintf(path, sizeof(path), "%s/present_%06u.png", dir, images);
                writePng(path, flipped.data(), w, h);
            }
        }
        GLsync shown = gl.FenceSync(SyncGpuCommandsComplete, 0);
        gl.Flush();
        if (gate.owns_lock())
            gate.unlock();
        if (presentPace && lastSwapUs)
        {
            if (fps <= 30)
            {
                nextSwapUs = 0;
                if (paceUs && q.vblanks >= 2)
                {
                    uint32_t wantPace = paceUs;
                    if (paceAdaptive && presentImageCount >= 6)
                    {
                        if (qDepth <= 1)
                            wantPace = std::max(wantPace, 32100u);
                        else if (qDepth <= 3)
                            wantPace = std::max(wantPace, 31850u);
                        else if (qDepth <= 5)
                            wantPace = std::max(wantPace, 31550u);
                    }
                    const uint64_t target = lastSwapUs + wantPace;
                    while (true)
                    {
                        const uint64_t now = ticksUs();
                        if (now >= target)
                            break;
                        const uint64_t rem = target - now;
#ifndef _WIN32
                        if (rem > 250)
                        {
                            usleep(useconds_t(std::min<uint64_t>(rem - 200, 10000)));
                            continue;
                        }
#else
                        if (rem > 2000)
                        {
                            SDL_Delay(Uint32((rem - 1500) / 1000));
                            continue;
                        }
#endif
                    }
                }
            }
            else
            {
                const uint32_t idealUs = 1000000u / fps;
                const bool panelCapsIt = (actualInterval >= 1 && refreshUs > 0 && refreshUs >= idealUs - 500u);
                if (panelCapsIt)
                {
                    nextSwapUs = 0;
                }
                else
                {
                    if (fps != lastFps || !nextSwapUs)
                        nextSwapUs = lastSwapUs + idealUs;
                    else
                        nextSwapUs += idealUs;
                    const uint64_t now0 = ticksUs();
                    if (now0 > nextSwapUs + idealUs)
                        nextSwapUs = now0;
                    const uint32_t margin = (actualInterval >= 1 && refreshUs > 0)
                                          ? std::min<uint32_t>(refreshUs / 4u, 1500u) : 0u;
                    const uint64_t target = nextSwapUs > margin ? nextSwapUs - margin : 0;
                    while (true)
                    {
                        const uint64_t now = ticksUs();
                        if (now >= target)
                            break;
                        const uint64_t rem = target - now;
#ifndef _WIN32
                        if (rem > 250)
                        {
                            usleep(useconds_t(std::min<uint64_t>(rem - 200, 10000)));
                            continue;
                        }
#else
                        if (rem > 2000)
                        {
                            SDL_Delay(Uint32((rem - 1500) / 1000));
                            continue;
                        }
#endif
                    }
                }
            }
        }
        lastFps = fps;
        SDL_GL_SwapWindow(window);
        lastSwapUs = ticksUs();
        const uint32_t at = perf::now();
        {
            std::lock_guard<std::mutex> guard(queueMutex);
            displayImages[q.image].shown = shown;
            displayFree.push_back(q.image);
            if (displayed.size() < 64)
                displayed.push_back(Displayed{ q.frame, at });
        }
        queueFree.notify_all();
    }
    gl.DeleteProgram(program);
    gl.Finish();
    SDL_GL_MakeCurrent(window, nullptr);
}

// Render thread: a free display image to compose into (waiting for the presenter when every one is queued or shown);
// the time waited in microseconds.
uint32_t Device::Impl::acquireImage()
{
    const uint64_t start = ticksUs();
    uint32_t image;
    GLsync shown;
    {
        std::unique_lock<std::mutex> guard(queueMutex);
        queueFree.wait(guard, [this] { return !displayFree.empty(); });
        image = displayFree.front();
        displayFree.erase(displayFree.begin());
        shown = displayImages[image].shown;
        displayImages[image].shown = nullptr;
    }
    if (shown)
    {
        // The presenter's draw of it is done before it is drawn again.
        for (int tries = 0; tries < 40; ++tries)
        {
            const GLenum r = gl.ClientWaitSync(shown, SyncFlushCommands, 50000000ull);
            if (r == AlreadySignaled || r == ConditionSatisfied || r == WaitFailed)
                break;
        }
        gl.DeleteSync(shown);
    }
    composing = int(image);
    windowFbo = displayImages[image].fbo;
    const uint32_t waited = uint32_t(ticksUs() - start);
    acquireWaitUs += waited;
    return waited;
}

// Render thread: the composed image queued for the presenter after a fence.
void Device::Impl::queueImage(uint32_t vblanks, uint32_t frame)
{
    if (composing < 0)
        return;
    GLsync fence = gl.FenceSync(SyncGpuCommandsComplete, 0);
    gl.Flush();
    {
        std::lock_guard<std::mutex> guard(queueMutex);
        displayQueue.push_back(Queued{ uint32_t(composing), vblanks, frame, fence });
    }
    queueReady.notify_one();
    composing = -1;
    windowFbo = 0;
}

// Render thread: framePresented for the images the presenter showed since the last call, at their display times.
void Device::Impl::reportDisplayed()
{
    Displayed shown[64];
    size_t n = 0;
    {
        std::lock_guard<std::mutex> guard(queueMutex);
        n = std::min<size_t>(displayed.size(), 64);
        std::copy(displayed.begin(), displayed.begin() + long(n), shown);
        displayed.clear();
    }
    for (size_t i = 0; i < n; ++i)
    {
        const FrameMeta& m = frameMeta[shown[i].frame % 16];
        const bool known = shown[i].frame && m.frame == shown[i].frame;
        perf::framePresented(shown[i].frame, known ? m.renderUs : 0, 0, known ? m.calls : 0,
                             known ? m.triangles : 0, shown[i].at ? shown[i].at : 1);
    }
}

void Device::Impl::swap(uint32_t vblanks, bool gameFrame, uint32_t frame)
{
    if (presentQueue && composing < 0)
        present(0, 0, 0, 0.0f, 0.0f);   // nothing composed yet: a black image
    drawFps(gameFrame);
    drawKeyboard();
    screenshot();
    if (presentQueue)
    {
        queueImage(vblanks, gameFrame ? frame : 0);
        return;
    }
    const uint32_t fps = targetFps.load(std::memory_order_relaxed);
    const uint32_t directPaceUs = fps <= 30 ? paceUs : (1000000u / fps);
    if (directPace && presentPace && directPaceUs && (fps > 30 || vblanks >= 2))
    {
        const uint32_t interval = swapIntervalMode >= 0 ? uint32_t(swapIntervalMode) : 0u;
        if (interval != swapInterval)
        {
            const int rc = SDL_GL_SetSwapInterval(int(interval));
            logInfo("gles: direct swap interval %u (rc=%d, actual=%d)", unsigned(interval), rc,
                    SDL_GL_GetSwapInterval());
            swapInterval = interval;
        }
        gl.Flush();
        if (lastDirectSwapUs)
        {
            const uint64_t target = lastDirectSwapUs + directPaceUs;
            while (true)
            {
                const uint64_t now = ticksUs();
                if (now >= target)
                    break;
                const uint64_t rem = target - now;
#ifndef _WIN32
                if (rem > 250)
                {
                    usleep(useconds_t(std::min<uint64_t>(rem - 200, 10000)));
                    continue;
                }
#else
                if (rem > 2000)
                {
                    SDL_Delay(Uint32((rem - 1500) / 1000));
                    continue;
                }
#endif
            }
        }
        const uint32_t start = perf::timed() ? perf::now() : 0;
        SDL_GL_SwapWindow(window);
        lastDirectSwapUs = ticksUs();
        if (perf::timed())
            perf::add(perf::FlipWait, perf::now() - start);
        return;
    }
    const uint32_t interval = vblanks >= 2 ? 2 : 1;
    if (interval != swapInterval)
    {
        if (SDL_GL_SetSwapInterval(int(interval)) != 0 && interval == 2)
            SDL_GL_SetSwapInterval(1);
        swapInterval = interval;
    }
    const bool timed = perf::timed();
    if (gpuProbe && gameFrame && (frame % 60 == 0))
    {
        const uint64_t f0 = ticksUs();
        gl.Finish();
        const uint32_t fUs = uint32_t(ticksUs() - f0);
        cx().stats.gpuProbeUs += fUs;
        cx().stats.gpuProbeMaxUs = std::max(cx().stats.gpuProbeMaxUs, fUs);
        ++cx().stats.gpuProbeCount;
    }
    const uint32_t start = timed ? perf::now() : 0;
    SDL_GL_SwapWindow(window);
    if (timed)
        perf::add(perf::FlipWait, perf::now() - start);
}

int Device::Impl::threadEntry(void* self)
{
    if (perf::enabled())
        perf::trackThread("render");
    static_cast<Impl*>(self)->run();
    return 0;
}

void Device::Impl::run()
{
    current = &mainCtx;
    const bool ok = initGl();
    if (!ok)
    {
        {
            LockGuard guard(lock);
            started = -1;
            slotFree.broadcast();
        }
        shutdownGl();
        return;
    }
    // The back buffer texture of each slot and the black texture are made by the game thread; their GL objects here.
    prepareTexture(black);
    {
        SDL_DisplayMode mode;
        if (SDL_GetCurrentDisplayMode(0, &mode) == 0 && mode.refresh_rate >= 20 && mode.refresh_rate <= 240)
            refreshUs = uint32_t(1000000 / mode.refresh_rate);
        if (early || spreadDeletes)
            logInfo("gles:%s%s; display refresh %.2f ms", early ? " gles_early on (textures and static buffers made "
                    "before their first draw, in idle time and the slack after a frame)" : "",
                    spreadDeletes ? " gles_spread_deletes on" : "", refreshUs / 1000.0);
    }
    if (presentQueueWanted)
        presentQueue = startPresenter();
    if (Config::getBool("linux_thread_nice", true))
        Thread::setCurrentPriority(Thread::PriorityHigh);
#ifdef __linux__
    if (directPace && !presentQueue && Config::getBool("linux_thread_nice", true))
        prctl(PR_SET_TIMERSLACK, 1, 0, 0, 0);
#endif
    {
        LockGuard guard(lock);
        started = 1;
        slotFree.broadcast();
    }
    uint32_t presents = 0;
    bool idleBackoff = false;
    while (true)
    {
        render::Frame* frame = nullptr;
        Handoff entry = {};
        Present image = {};
        bool queued = false;
        bool repeat = false;
        bool warm = false;
        bool idle = false;
        const bool mainEarly = early && !pipeline;
        {
            LockGuard guard(lock);
            while (running && !pending && !(pipeline ? handoffCount : jobCount)
                   && !programWarmPending.load(std::memory_order_relaxed))
            {
                // Nothing to draw: the backlogs (gles_early, gles_spread_deletes), unless the last round found nothing
                // ready; then a short wait before trying again.
                const bool backlogged = (mainEarly && earlyCount.load(std::memory_order_relaxed))
                                     || (spreadDeletes && backlog.size());
                if (backlogged && !idleBackoff)
                {
                    idle = true;
                    break;
                }
                // The keyboard needs images even while the game presents none.
                if (ime::pending())
                {
                    if (!wake.waitFor(50) && !pending && !(pipeline ? handoffCount : jobCount))
                    {
                        repeat = true;
                        break;
                    }
                }
                else if (backlogged)
                {
                    wake.waitFor(15);
                    idleBackoff = false;
                }
                else
                {
                    wake.wait();
                }
            }
            if (!running)
                break;
            if (repeat || idle)
            {
            }
            else if (programWarmPending.exchange(false))
            {
                warm = true;
                programListPath = programListRequest;
            }
            else if (pipeline && handoffCount)
            {
                // A frame the second context resolved, uploaded and drew the reflections of.
                entry = std::move(handoff[handoffFirst]);
                handoffFirst = (handoffFirst + 1) % Slots;
                --handoffCount;
                frame = entry.frame;
            }
            else if (!pipeline && jobCount)
            {
                frame = jobs[jobFirst];
                jobFirst = (jobFirst + 1) % Slots;
                --jobCount;
            }
            else
            {
                image = pendingPresent;
                pending = false;
            }
            queued = true;
        }
        if (repeat)
        {
            present(lastTexture, lastWidth, lastHeight, lastU1, lastV1);
            swap(1);
            continue;
        }
        if (idle)
        {
            // A few milliseconds at a time, so a frame that comes waits little.
            const uint64_t until = ticksUs() + 3000;
            uint32_t done = 0;
            if (spreadDeletes)
                done += deleteBacklog(until, false);
            if (mainEarly)
                done += earlyWork(until, true);
            ++earlyStats.idleRounds;
            idleBackoff = done == 0;
            continue;
        }
        if (warm)
        {
            warmPrograms();
            continue;
        }
        const bool timed = perf::timed() && queued;
        const bool observed = queued && (timed || perf::frameObserved());
        const uint64_t frameStartUs = (timed || early || spreadDeletes) ? ticksUs() : 0;
        const uint32_t start = timed ? perf::now() : 0;
        if (frame)
        {
            uint64_t mark = statsOn ? ticksUs() : 0;
            const auto lap = [this, &mark](uint64_t& sum) {
                if (!statsOn)
                    return;
                const uint64_t now = ticksUs();
                sum += now - mark;
                mark = now;
            };
            // With gles_split the planner resolves the frame (no GL in it), before planning it.
            if (frame->resolve && !pipeline && !split)
                frame->resolve(*frame);
            lap(cx().stats.resolveUs);
            uint32_t calls = 0, triangles = 0;
            if (timed && perf::enabled())
            {
                calls = frame->drawCount;
                for (uint32_t i = 0; i < frame->drawCount; ++i)
                {
                    const render::DrawCall& d = frame->draws[i];
                    triangles += d.state.primitive == render::PrimitiveTriangles ? d.count / 3
                               : d.count > 2 ? d.count - 2 : 0;
                }
            }
            std::unique_lock<std::mutex> mainGate(glTestMutex, std::defer_lock);
            if (pipeline)
            {
                const uint64_t drawStart = hitchOn ? ticksUs() : 0;
                hitchUploadUs = hitchWaitUs = hitchProgramUs = 0;
                if (glTestLock)
                    mainGate.lock();
                const Garbage g = { std::move(entry.textures), std::move(entry.renderbuffers),
                                    std::move(entry.buffers) };
                purgeGarbage(g);
                deleteGarbage(g);
                if (entry.uploadFence)
                {
                    const uint64_t w0 = (statsOn || hitchOn) ? ticksUs() : 0;
                    waitFence(entry.uploadFence, "second context upload", frame->index);
                    const uint64_t wUs = (statsOn || hitchOn) ? ticksUs() - w0 : 0;
                    if (statsOn)
                        cx().stats.waitAuxUs += wUs;
                    if (hitchOn)
                        hitchWaitUs += wUs;
                    gl.DeleteSync(entry.uploadFence);
                    for (GLuint& name : cx().state.textures)
                        name = ~0u;
                    for (const Texture*& t : cx().lastBoundTex)
                        t = nullptr;
                }
                if (entry.fence)
                {
                    if (pipeDeferWait && entry.split)
                    {
                        pendingAuxFence = entry.fence;
                        pendingAuxFrame = frame->index;
                    }
                    else
                    {
                        const uint64_t w0 = (statsOn || hitchOn) ? ticksUs() : 0;
                        waitFence(entry.fence, "second context", frame->index);
                        const uint64_t wUs = (statsOn || hitchOn) ? ticksUs() - w0 : 0;
                        if (statsOn)
                            cx().stats.waitAuxUs += wUs;
                        if (hitchOn)
                            hitchWaitUs += wUs;
                        gl.DeleteSync(entry.fence);
                    }
                }
                if (!entry.uploadFence && !pendingAuxFence)
                {
                    // Textures the second context uploaded or drew are seen after binding them again (GL shared objects).
                    for (GLuint& name : cx().state.textures)
                        name = ~0u;
                    for (const Texture*& t : cx().lastBoundTex)
                        t = nullptr;
                }
                drawScenes(*frame, 0, entry.lead);
                drawScenes(*frame, entry.split, frame->sceneCount);
                consumeAuxFence();
                // The second context's later frames wait for this one's draws on the GPU (waitMain).
                GLsync done = gl.FenceSync(SyncGpuCommandsComplete, 0);
                gl.Flush();
                GLsync old;
                {
                    LockGuard guard(lock);
                    old = mainFences[frame->index % Slots];
                    mainFences[frame->index % Slots] = done;
                    mainFinished = frame->index;
                    mainDone.broadcast();
                }
                if (old)
                    gl.DeleteSync(old);
                if (hitchOn)
                {
                    const uint64_t total = ticksUs() - drawStart;
                    const uint64_t other = hitchWaitUs + hitchUploadUs + hitchProgramUs;
                    perf::renderPart(perf::RenderPlan, uint32_t(hitchWaitUs));
                    perf::renderPart(perf::RenderUploadWait, uint32_t(hitchUploadUs));
                    perf::renderPart(perf::RenderScenes, uint32_t(total > other ? total - other : 0));
                    perf::renderPart(perf::RenderSceneCount, frame->sceneCount);
                    perf::renderPart(perf::RenderDrawCount, frame->drawCount);
                }
            }
            else if (split)
            {
                const uint64_t drawStart = hitchOn ? ticksUs() : 0;
                hitchUploadUs = hitchWaitUs = hitchProgramUs = 0;
                drawFrameSplit(*frame);
                if (hitchOn)
                {
                    // The draws: the replay without its plan waits, uploads and program creations.
                    const uint64_t total = ticksUs() - drawStart;
                    const uint64_t other = hitchWaitUs + hitchUploadUs + hitchProgramUs;
                    perf::renderPart(perf::RenderPlan, uint32_t(hitchWaitUs));
                    perf::renderPart(perf::RenderUploadWait, uint32_t(hitchUploadUs));
                    perf::renderPart(perf::RenderScenes, uint32_t(total > other ? total - other : 0));
                    perf::renderPart(perf::RenderSceneCount, frame->sceneCount);
                    perf::renderPart(perf::RenderDrawCount, frame->drawCount);
                }
            }
            else
            {
                drawFrame(*frame);
            }
            lap(cx().stats.drawFrameUs);
            // GL errors of the frame's draws: the first 16 in the log (when timing_log is enabled).
            static uint32_t s_glErrors = 0;
            if (statsOn && s_glErrors < 16)
                for (GLenum e = gl.GetError(); e != GL_NO_ERROR && s_glErrors < 16; e = gl.GetError())
                    logError("gles: GL error 0x%04x in frame %u", unsigned(e), unsigned(frame->index)), ++s_glErrors;
            Slot& slot = slots[frame->index % Slots];
            const uint32_t index = frame->index, vblanks = slot.vblanks;
            const uint64_t presentStart = hitchOn ? ticksUs() : 0;
            present(slot.offscreen ? slot.offscreen->name : 0, frame->width, frame->height, 1.0f, 1.0f);
            if (hitchOn)
                perf::renderPart(perf::RenderScenes, uint32_t(ticksUs() - presentStart));   // the present with the draws
            lap(cx().stats.presentUs);
            {
                // Every draw is issued: GL has read the slot's data.
                LockGuard guard(lock);
                slot.inFlight = false;
                completed.store(std::max(completed.load(), index), std::memory_order_release);
                slotFree.broadcast();
            }
            const uint64_t swapStart = ticksUs();
            const uint32_t workUs = uint32_t(swapStart - frameStartUs) - std::min(uint32_t(swapStart - frameStartUs),
                                                                                    acquireWaitUs);
            if (statsOn && presentQueue)
            {
                cx().stats.acquireUs += acquireWaitUs;
                cx().stats.acquireMaxUs = std::max(cx().stats.acquireMaxUs, acquireWaitUs);
            }
            acquireWaitUs = 0;
            swap(vblanks, true, index);
            if (hitchOn)
                perf::renderPart(perf::RenderSwap, uint32_t(ticksUs() - swapStart));
            // Programs met since the last write: the list rewritten (by a writer thread) at most every 5 s.
            if (programListDirty && ticksUs() - programListSavedUs > 5000000)
                saveProgramList(false);
            if (mainGate.owns_lock())
                mainGate.unlock();
            lap(cx().stats.swapUs);
            if (statsOn)
                ++batchStats.frames;
            if (worldBatch)
                ++worldStats.frames;
            if (statsOn && ++cx().stats.frames == 120)
            {
                const double n = cx().stats.frames;
                const double setup = double(cx().stats.drawFrameUs) - double(cx().stats.drawCallUs) - double(cx().stats.uploadUs);
                logInfo("gles: per frame: resolve %.1f ms, draws %.1f ms (%u draws: %.1f us each in the draw call, "
                        "%.1f us of setup), uploads %.2f ms (arena %.0f KB, constants %.0f KB, %.1f buffers %.0f KB), "
                        "present %.1f ms, swap %.1f ms | programs %.0f, texture binds %.0f, sampler sets %.0f, block "
                        "binds %.0f", cx().stats.resolveUs / n / 1000.0, cx().stats.drawFrameUs / n / 1000.0,
                        unsigned(cx().stats.draws / n), cx().stats.draws ? cx().stats.drawCallUs / double(cx().stats.draws) : 0.0,
                        cx().stats.draws ? setup / double(cx().stats.draws) : 0.0, cx().stats.uploadUs / n / 1000.0,
                        cx().stats.arenaBytes / n / 1024.0, cx().stats.constantBytes / n / 1024.0, cx().stats.bufferUploads / n,
                        cx().stats.bufferBytes / n / 1024.0, cx().stats.presentUs / n / 1000.0, cx().stats.swapUs / n / 1000.0,
                        cx().stats.programs / n, cx().stats.textureBinds / n, cx().stats.samplerSets / n, cx().stats.blockBinds / n);
                const double draws = cx().stats.draws ? double(cx().stats.draws) : 1.0;
                std::string passes;
                for (const auto& e : cx().stats.passDraws)
                {
                    char part[96];
                    const auto usIt = cx().stats.passUs.find(e.first);
                    if (usIt != cx().stats.passUs.end() && usIt->second > 0)
                        snprintf(part, sizeof(part), "%s%s %.0f (%.2f ms)", passes.empty() ? "" : ", ",
                                 e.first.c_str(), e.second / n, usIt->second / n / 1000.0);
                    else
                        snprintf(part, sizeof(part), "%s%s %.0f", passes.empty() ? "" : ", ", e.first.c_str(),
                                 e.second / n);
                    passes += part;
                }
                logInfo("gles: per draw: uniform calls %.2f (%.2f skipped as unchanged), attribute pointers %.2f "
                        "(%.2f skipped), merged static %.1f/frame | draws per frame by pass: %s", cx().stats.uniformCalls / draws,
                        cx().stats.uniformSkips / draws, cx().stats.pointerCalls / draws, cx().stats.pointerSkips / draws,
                        cx().stats.mergedStaticDraws / n, passes.c_str());
                if (cx().stats.gpuProbeCount)
                {
                    logInfo("gles: gpu_probe: glFinish avg %.2f ms (max %.2f ms, n=%u)",
                            cx().stats.gpuProbeUs / double(cx().stats.gpuProbeCount) / 1000.0,
                            cx().stats.gpuProbeMaxUs / 1000.0, unsigned(cx().stats.gpuProbeCount));
                }
                if (presentQueue)
                {
                    logInfo("gles: present_queue: acquire avg %.2f ms (max %.2f ms), presenter fence avg %.2f ms (max %.2f ms)",
                            cx().stats.acquireUs / n / 1000.0, cx().stats.acquireMaxUs / 1000.0,
                            presenterWaitUs.exchange(0) / n / 1000.0, presenterWaitMaxUs.exchange(0) / 1000.0);
                }
                if (pipeline)
                {
                    logInfo("gles: pipeline main: waitAux avg %.2f ms, main VAOs %u, aux VAOs %u",
                            cx().stats.waitAuxUs / n / 1000.0, unsigned(cx().vaos.size()),
                            unsigned(auxCtx.vaos.size()));
                }
                if (createdPrograms)
                {
                    logInfo("gles: programs created since the last line: %u, %.1f ms in all, longest %.1f ms; %u in all",
                            unsigned(createdPrograms), createdProgramUs / 1000.0, createdProgramMaxUs / 1000.0,
                            unsigned(cx().programs.size()));
                    createdPrograms = 0;
                    createdProgramUs = createdProgramMaxUs = 0;
                }
                if (early || spreadDeletes)
                {
                    EarlyStats e;
                    {
                        std::lock_guard<std::mutex> guard(earlyMutex);
                        e = earlyStats;
                        earlyStats = EarlyStats();
                    }
                    logInfo("gles: off the frames since the last line: %u textures and %u static buffers made early "
                            "(%.1f MB decoded, %.1f ms, longest %.1f ms, %u queued), %u GL objects deleted (%.1f ms, "
                            "%u waiting); %u idle rounds, %u slack rounds (%.1f ms)", unsigned(e.textures),
                            unsigned(e.buffers), e.bytes / 1048576.0, e.uploadUs / 1000.0, e.maxUs / 1000.0,
                            unsigned(earlyCount.load()), unsigned(e.deletes), e.deleteUs / 1000.0,
                            unsigned(backlog.size()), unsigned(e.idleRounds), unsigned(e.slackRounds),
                            e.slackUs / 1000.0);
                }
                if (split && splitStats.frames)
                {
                    const double f = splitStats.frames;
                    const Stats& a = auxCtx.stats;
                    logInfo("gles: split per frame: resolve %.2f ms and planner %.2f ms (helper core), replay %.2f ms (of it %.2f ms waiting "
                            "for the plan), %.0f KB of plan; planner per draw: uniform calls %.2f, attribute pointers "
                            "%.2f, texture binds %.2f, sampler binds %.2f, programs %.1f per frame",
                            splitResolveUs.exchange(0) / f / 1000.0, splitPlanUs.exchange(0) / f / 1000.0,
                            splitStats.replayUs / f / 1000.0,
                            splitStats.waitUs / f / 1000.0, splitStats.words * 4.0 / f / 1024.0,
                            a.draws ? double(a.uniformCalls) / a.draws : 0.0,
                            a.draws ? double(a.pointerCalls) / a.draws : 0.0,
                            a.draws ? double(a.textureBinds) / a.draws : 0.0,
                            a.draws ? double(a.samplerSets) / a.draws : 0.0, a.programs / f);
                    logInfo("gles: split uploads per frame: %.2f decoded on the helper (%.2f of them while planning, "
                            "%.2f ms decoding), %.2f handed to GL by the render thread (%.2f ms)",
                            splitDecodes.exchange(0) / f, splitDecodesLate.exchange(0) / f,
                            splitDecodeUs.exchange(0) / f / 1000.0, splitStats.uploads / f,
                            splitStats.uploadUs / f / 1000.0);
                    if (staticBuffers)
                        logInfo("gles: static buffers per frame: %.0f draws from GL buffers, %.1f vertex array binds, %.2f "
                                "new vertex arrays (%u in all), %.1f KB uploaded", splitStats.staticDraws / f,
                                splitStats.vaoBinds / f, splitStats.vaoCreates / f, unsigned(cx().vaos.size()),
                                splitStats.staticBytes / f / 1024.0);
                    logInfo("gles: split replay GL calls/frame: programs %.1f, fbos %.1f, vaos %.1f, tex %.1f, samp %.1f, "
                            "uniforms %.1f, pixel %.1f, drawElem %.0f, drawArr %.0f, static %.0f | batch2d_rm %.1f, sort_runs %.1f",
                            splitStats.programBinds / f, splitStats.fboBinds / f, splitStats.vaoBinds / f,
                            splitStats.texBinds / f, splitStats.samplerBinds / f, splitStats.uniformCalls / f,
                            splitStats.pixelCalls / f, splitStats.drawElements / f, splitStats.drawArrays / f,
                            splitStats.staticDraws / f, splitStats.batched2dRemoved / f, splitStats.sortedOpaqueRuns / f);
                    splitStats = SplitStats();
                    auxCtx.stats = Stats();
                }
                if (worldBatch && worldStats.frames)
                {
                    const double f = worldStats.frames;
                    logInfo("gles: world_batch per frame: %.0f static world draws, %.0f drawn from bakes (%.0f merged into "
                            "%.0f GL draws with the single ones), %.0f waiting for their chunk, %.0f not baked; %.1f "
                            "bakes (%.2f ms), merge work %.2f ms, %.0f indices, %.2f seals (%.2f ms); cache %u entries, "
                            "%u chunks, %.1f MB, %u dropped for freed memory, %u resets; worst relative difference "
                            "from the single product %.2g",
                            worldStats.candidates / f, worldStats.baked / f, worldStats.merged / f,
                            worldStats.glDraws / f, worldStats.pending / f, worldStats.unbaked / f,
                            worldStats.bakes / f, worldStats.bakeUs / f / 1000.0, worldStats.mergeUs / f / 1000.0,
                            worldStats.indices / f, worldStats.seals / f, worldStats.sealUs / f / 1000.0,
                            unsigned(bakeCache.size()), unsigned(bakeChunks.size()), bakeBytes / 1048576.0,
                            unsigned(worldStats.invalidated), unsigned(worldStats.resets),
                            double(worldStats.worstError));
                    worldStats = WorldStats();
                }
                if (worldBatchTest && batchStats.frames)
                {
                    const double f = batchStats.frames;
                    logInfo("gles: world_batch_test per frame: %.0f candidate draws in %.0f materials; %.0f of them merged, "
                            "%.0f GL draws for the candidates; %.0f vertices transformed; CPU %.2f ms (grouping, "
                            "transforms, copies), merged draws %.2f ms", batchStats.candidates / f, batchStats.groups / f,
                            batchStats.merged / f, batchStats.glDraws / f, batchStats.vertices / f,
                            batchStats.cpuUs / f / 1000.0, batchStats.drawUs / f / 1000.0);
                    batchStats = BatchStats();
                }
                const Stats& st = cx().stats;
                const uint32_t joined = drawAnalysis ? st.mergeSameVertices + st.mergeCopy : 0;
                if (drawAnalysis)
                {
                logInfo("gles: merge potential per frame: %.0f draws, %.0f could join the draw before them (%.0f on the "
                        "same vertices, %.0f with %.1f KB of vertices copied) in %.0f runs: %.0f GL draws after merging "
                        "| not joinable: state differs %.0f, viewport %.0f, vertex constants %.0f, fragment constants "
                        "%.0f, strips or fans %.0f", st.mergeSeen / n, joined / n, st.mergeSameVertices / n,
                        st.mergeCopy / n, st.mergeCopyBytes / n / 1024.0, st.mergeRuns / n, (st.mergeSeen - joined) / n,
                        st.mergeState / n, st.mergeViewport / n, st.mergeVertexConstants / n,
                        st.mergeFragmentConstants / n, st.mergeStrips / n);
                uint32_t pairs = 0;
                for (uint32_t vp = 0; vp < render::VpCount; ++vp)
                    pairs += st.batchProgramPairs[vp];
                logInfo("gles: batching potential per frame: %.0f draws in runs of equal state (vertex constants free): "
                        "runs of 2-3 %.1f, 4-7 %.1f, 8-15 %.1f, 16-31 %.1f, 32+ %.1f; %.0f GL draws after batching "
                        "without a slot limit; %.1f KB of vertices and %.0f indices in the runs",
                        st.batchDraws / n, st.batchRuns[0] / n, st.batchRuns[1] / n, st.batchRuns[2] / n,
                        st.batchRuns[3] / n, st.batchRuns[4] / n, (st.mergeSeen - pairs) / n,
                        st.batchVertexBytes / n / 1024.0, st.batchIndices / n);
                std::string sources;
                for (uint32_t vp = 0; vp < render::VpCount; ++vp)
                {
                    const uint32_t* k = st.sourceDraws[vp];
                    if (!(k[0] + k[1] + k[2]))
                        continue;
                    char part[160];
                    snprintf(part, sizeof(part), "%s%s %.0f (arena %.0f, static %.0f, rewritten %.0f; %.0f k tris)",
                             sources.empty() ? "" : ", ", render::vertexProgram(render::VertexProgram(vp)).name,
                             (k[0] + k[1] + k[2]) / n, k[0] / n, k[1] / n, k[2] / n, st.sourceTriangles[vp] / n / 1000.0);
                    sources += part;
                }
                logInfo("gles: draws per frame by vertex program and vertex source: %s", sources.c_str());
                logInfo("gles: static world per frame: %.0f draws, %.0f opaque in %.0f materials (by scene), %.0f "
                        "blended in %.0f materials", st.worldStatic / n, (st.worldStatic - st.worldBlended) / n,
                        st.worldOpaqueKeys / n, st.worldBlended / n, st.worldBlendedKeys / n);
                std::vector<std::pair<uint32_t, uint64_t>> classes;
                for (const auto& c : st.textureClasses)
                    classes.emplace_back(c.second, c.first);
                std::sort(classes.rbegin(), classes.rend());
                std::string top;
                for (size_t i = 0; i < classes.size() && i < 8; ++i)
                {
                    const uint64_t c = classes[i].second;
                    char part[80];
                    snprintf(part, sizeof(part), "%s%ux%u f%u l%u%s %.0f", top.empty() ? "" : ", ",
                             unsigned(c >> 16 & 0xffff), unsigned(c >> 32 & 0xffff), unsigned(c & 0xff),
                             unsigned(c >> 8 & 0xff), (c >> 48) ? " cube" : "", classes[i].first / n);
                    top += part;
                }
                logInfo("gles: static world with texture arrays: %.0f opaque materials (by scene) when textures of one "
                        "size and format share an array; %u size/format classes, most used (draws/frame): %s",
                        st.worldOpaqueClassKeys / n, unsigned(classes.size()), top.c_str());
                for (uint32_t vp = 0; vp < render::VpCount; ++vp)
                {
                    if (!st.batchProgramDraws[vp])
                        continue;
                    const render::VertexProgramInfo& info = render::vertexProgram(render::VertexProgram(vp));
                    std::string fields;
                    uint32_t differingFloats = 0;
                    for (uint32_t f = 0; f < info.fieldCount && f < 16; ++f)
                    {
                        if (!st.batchFieldDiffs[vp][f])
                            continue;
                        char part[96];
                        snprintf(part, sizeof(part), "%s%s[%u] %.0f%%", fields.empty() ? "" : ", ", info.fields[f].name,
                                 unsigned(info.fields[f].count / 4),
                                 100.0 * st.batchFieldDiffs[vp][f] / std::max(1u, st.batchProgramPairs[vp]));
                        fields += part;
                        differingFloats += info.fields[f].count;
                    }
                    logInfo("gles: batching %s: %.0f draws/frame in runs, %u vec4 constants, of them differing "
                            "between neighbours %u vec4: %s", info.name, st.batchProgramDraws[vp] / n,
                            unsigned(info.constantFloats / 4), unsigned(differingFloats / 4),
                            fields.empty() ? "none" : fields.c_str());
                }
                }
                cx().stats = Stats();
            }
            if (observed)
            {
                const uint32_t renderUs = timed ? perf::now() - start : 0;
                if (timed)
                    perf::add(perf::Render, renderUs);
                if (presentQueue)
                {
                    // At the times the presenter showed the images (this one or the ones before).
                    frameMeta[index % 16] = FrameMeta{ index, renderUs, calls, triangles };
                    reportDisplayed();
                }
                else
                {
                    perf::framePresented(index, renderUs, 0, calls, triangles);
                }
            }
            shown = Present{};
            // The backlogs in the time this frame left before the next one's vblank.
            slackWork(workUs, vblanks);
        }
        else
        {
            presentLayer(image);
            swap(1);
            shown = image;
            if (observed && presentQueue)
                reportDisplayed();
            else if (observed)
                perf::framePresented(0, timed ? perf::now() - start : 0, 0, 0, 0);
        }
        if (++presents == 1)
            logInfo("gles: first image shown");
    }
    collectGarbage(true);
    if (presentQueue)
        stopPresenter();
    shutdownGl();
}

// ---- Device --------------------------------------------------------------------------------------------------------

Device& Device::get()
{
    static Device device;
    return device;
}

Device::Device()
    :   m_impl(nullptr)
{
}

Device::~Device()
{
}

bool Device::init()
{
    if (m_impl)
        return true;
    if (!SDL_WasInit(SDL_INIT_VIDEO) && SDL_InitSubSystem(SDL_INIT_VIDEO) != 0)
    {
        logError("gles: SDL video: %s", SDL_GetError());
        return false;
    }
    m_impl = new Impl();
    Impl& impl = *m_impl;
    impl.cullSwap = Config::getBool("cull_swap", false);
    impl.fpsOn.store(Config::getBool("show_fps", false));
    // Off by default: on the RG34XX's Mali-G31 they cost more in uploads than they save (docs/PERF_60FPS_PLAN.md).
    impl.vbo = Config::getBool("gles_vbo", false);
    impl.statsOn = Config::getBool("timing_log", false);
    impl.gpuProbe = Config::getBool("gpu_probe", false);
    impl.hitchOn = perf::hitch();
    impl.ubo = Config::getBool("gles_ubo", false);
    impl.pipeline = Config::getBool("gles_pipeline", true);
    impl.pipeSkipCopy = Config::getBool("gles_pipe_skip_copy", true);
    impl.pipePreResolve = Config::getBool("gles_pipe_preresolve", true);
    impl.pipeBalance = Config::getBool("gles_pipe_balance", true);
    impl.pipeDeferWait = Config::getBool("gles_pipe_defer_wait", true);
    impl.fastDraw = Config::getBool("gles_fast_draw", true);
    impl.flushFbo = Config::getBool("gles_flush_fbo", false);
    impl.worldBatchTest = Config::getBool("world_batch_test", false);
    impl.worldBatch = Config::getBool("world_batch", false);
    // gles_pipeline is on by default; gles_split=on draws via the single-context split replay instead.
    impl.split = Config::getBool("gles_split", false);
    impl.staticBuffers = Config::getBool("gles_static", true);
    impl.batch2d = Config::getBool("gles_batch_2d", true);
    impl.sortOpaque = Config::getBool("gles_sort_opaque", true);
    impl.fastBind = Config::getBool("gles_fast_bind", true);
    impl.mergeStatic = Config::getBool("gles_merge_static", true);
    if (impl.split && impl.batch2d)
        impl.splitBatchVerts.resize(Impl::SplitBatchCap);
    // The frame-time spikes (docs/PERF_60FPS_PLAN.md, "1% lows"). gles_early and gles_spread_deletes are on by
    // default: on the R36S they took every race hitch over 60 ms away (worst frame ~180 ms to ~58 ms).
    impl.early = Config::getBool("gles_early", true);
    impl.earlyMinFreeMb = uint32_t(std::max(0, Config::getInt("gles_early_min_free_mb", 160)));
    impl.spreadDeletes = Config::getBool("gles_spread_deletes", true);
    impl.presentQueueWanted = Config::getBool("gles_present_queue", true);
    impl.presentImageCount = uint32_t(std::max(2, std::min<int>(Impl::MaxPresentImages,
                                                                 Config::getInt("gles_present_images", 2))));
    impl.presentPace = Config::getBool("gles_present_pace", true);
    impl.directPace = Config::getBool("gles_direct_pace", false);
    impl.paceUs = uint32_t(std::max(0, Config::getInt("gles_pace_us", 31200)));
    impl.paceAdaptive = Config::getBool("gles_pace_adaptive", true);
    impl.swapIntervalMode = Config::getInt("gles_swap_interval", -1);
    const int rawFps = Config::getInt("frame_rate", 30);
    const uint32_t normFps = rawFps <= 45 ? 30u : rawFps <= 75 ? 60u : rawFps <= 105 ? 90u : 120u;
    impl.targetFps.store(normFps, std::memory_order_relaxed);
    logInfo("gles: target frame rate %u fps", unsigned(normFps));
    if (impl.split)
        impl.pipeline = impl.vbo = impl.ubo = impl.worldBatch = impl.worldBatchTest = false;
    if (impl.worldBatch)
        impl.pipeline = impl.vbo = impl.ubo = false;    // world_batch draws on the serial path with client arrays
    impl.bakeBudget = uint64_t(std::max(16, Config::getInt("world_batch_mb", 64))) << 20;
    impl.drawAnalysis = Config::getBool("gles_draw_analysis", false) && Config::getBool("timing_log", false);
    impl.glTestLock = getenv("NFSU_GLES_LOCK") != nullptr;
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 5);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 6);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 5);
    SDL_DisplayMode mode;
    int width = 640, height = 480;
    if (SDL_GetDesktopDisplayMode(0, &mode) == 0 && mode.w > 0 && mode.h > 0)
    {
        width = mode.w;
        height = mode.h;
    }
    impl.window = SDL_CreateWindow("Need for Speed Underground", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                                   width, height, SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN_DESKTOP);
    if (!impl.window)
    {
        logError("gles: SDL_CreateWindow: %s", SDL_GetError());
        delete m_impl;
        m_impl = nullptr;
        return false;
    }
    SDL_ShowCursor(SDL_DISABLE);
    SDL_GL_GetDrawableSize(impl.window, &width, &height);
    s_displayWidth.store(uint32_t(width));
    s_displayHeight.store(uint32_t(height));

    impl.layerMaster.assign(size_t(WindowStride) * MaxWindowHeight, 0);
    for (Slot& s : impl.slots)
    {
        s.scenes.resize(SlotScenes);
        s.draws.resize(SlotDraws);
        s.viewports.resize(SlotViewports);
        s.constants.resize(SlotConstants);
        s.vertices = static_cast<uint8_t*>(aligned_alloc(64, SlotVertexBytes));
        if (!s.vertices)
            fatal("gles: out of memory for the frame slots");
    }
    render::TextureDesc black = { texture::FormatARGB8888, 1, false, false, 1, 1 };
    impl.black = static_cast<Texture*>(createTexture(black));
    static const uint8_t texel[4] = { 0, 0, 0, 255 };
    writeTexture(impl.black, 0, 0, texel, 4);

    impl.running = true;
    const int renderPrio = Config::getBool("linux_thread_nice", true) ? 0 : Thread::PriorityHigh;
    impl.thread = new Thread("render", &Impl::threadEntry, m_impl, renderPrio, 256 * 1024,
                             cores::renderMask());
    impl.thread->start();
    {
        LockGuard guard(impl.lock);
        while (!impl.started)
            impl.slotFree.wait();
    }
    if (impl.started < 0)
    {
        shutdown();
        return false;
    }
    if (impl.pipeline)
    {
        if (impl.pipePreResolve)
        {
            const int prepMask = Config::getBool("unpin_light_threads", true)
                               ? (Thread::Cpu0 | Thread::Cpu1 | Thread::Cpu2 | Thread::Cpu3)
                               : cores::mask(cores::Helper);
            const int prepPrio = Config::getBool("linux_thread_nice", true)
                               ? (Thread::PriorityNormal - 16) : Thread::PriorityHigh;
            impl.pipeResolveThread = new Thread("gles_prep", &Impl::pipeResolveEntry, m_impl, prepPrio,
                                                256 * 1024, prepMask);
            impl.pipeResolveThread->start();
        }
        impl.auxThread = new Thread("render2", &Impl::auxEntry, m_impl, Thread::PriorityHigh, 256 * 1024,
                                    cores::mask(cores::Audio));
        impl.auxThread->start();
    }
    if (impl.split)
    {
        impl.splitThread = new Thread("gles_plan", &Impl::splitEntry, m_impl, Thread::PriorityHigh, 256 * 1024,
                                      cores::mask(cores::Audio));
        impl.splitThread->start();
    }
    logInfo("gles device ready: display %dx%d", width, height);
    return true;
}

void Device::shutdown()
{
    if (!m_impl)
        return;
    Impl& impl = *m_impl;
    if (impl.thread)
    {
        {
            LockGuard guard(impl.lock);
            impl.running = false;
            impl.wake.signal();
            impl.auxWake.broadcast();
            impl.mainDone.broadcast();
        }
        if (impl.pipeResolveThread)
        {
            {
                LockGuard guard(impl.pipeResolveMutex);
                impl.pipeResolveStop = true;
                impl.pipeResolveWake.broadcast();
                impl.pipeResolveDone.broadcast();
            }
            impl.pipeResolveThread->join();
            delete impl.pipeResolveThread;
            impl.pipeResolveThread = nullptr;
        }
        if (impl.auxThread)
        {
            impl.auxThread->join();
            delete impl.auxThread;
            impl.auxThread = nullptr;
        }
        if (impl.splitThread)
        {
            {
                LockGuard guard(impl.splitMutex);
                impl.splitStart.broadcast();
                impl.splitProgress.broadcast();
            }
            impl.splitThread->join();
            delete impl.splitThread;
            impl.splitThread = nullptr;
        }
        impl.thread->join();
        delete impl.thread;
        impl.thread = nullptr;
    }
    ime::shutdown();
    for (Slot& s : impl.slots)
        free(s.vertices);
    if (impl.window)
        SDL_DestroyWindow(impl.window);
    delete m_impl;
    m_impl = nullptr;
}

void Device::writeFront(const uint16_t* pixels, uint32_t stride, uint32_t width, uint32_t height, const Rect& area)
{
    Impl& impl = *m_impl;
    width = std::min<uint32_t>(width, MaxWindowWidth);
    height = std::min<uint32_t>(height, MaxWindowHeight);
    Rect r = { area.x0 > 0 ? area.x0 : 0, area.y0 > 0 ? area.y0 : 0,
               area.x1 < int(width) ? area.x1 : int(width), area.y1 < int(height) ? area.y1 : int(height) };
    if (r.empty())
        return;
    bool newWindow = false;
    {
        LwLockGuard guard(impl.layerLock);
        if (width != impl.layerWidth || height != impl.layerHeight)
        {
            // A new window: the old pixels are gone.
            impl.layerWidth = width;
            impl.layerHeight = height;
            std::fill(impl.layerMaster.begin(), impl.layerMaster.end(), 0);
            impl.layerStale = Rect{ 0, 0, int(WindowStride), int(MaxWindowHeight) };
            newWindow = true;
        }
        for (int y = r.y0; y < r.y1; ++y)
            memcpy(&impl.layerMaster[size_t(y) * WindowStride + r.x0], pixels + size_t(y) * stride + r.x0,
                   size_t(r.x1 - r.x0) * 2);
        impl.layerStale.unite(r);
    }
    LockGuard guard(impl.lock);
    if (newWindow)
        impl.layerValid = Rect{};
    impl.layerValid.unite(r);
    impl.pendingPresent = Impl::Present{ width, height, impl.layerValid };
    impl.pending = true;
    impl.wake.signal();
}

void Device::toggleFps()
{
    const bool on = !m_impl->fpsOn.load();
    m_impl->fpsOn.store(on);
    logInfo("gles: frame rate meter %s", on ? "on" : "off");
}

void Device::setTargetFps(uint32_t fps)
{
    const uint32_t norm = fps <= 45u ? 30u : fps <= 75u ? 60u : fps <= 105u ? 90u : 120u;
    if (!m_impl)
        return;
    const uint32_t prev = m_impl->targetFps.exchange(norm, std::memory_order_relaxed);
    if (prev != norm)
        logInfo("gles: target frame rate %u fps", unsigned(norm));
}

void Device::setGamma(float gamma)
{
    uint32_t bits;
    memcpy(&bits, &gamma, sizeof(bits));
    m_impl->gammaBits.store(bits);
}

// fit_4_3=pillarbox (default): the largest centred rectangle of the image's aspect; stretch: the whole display.
Rect Device::windowRect(uint32_t width, uint32_t height)
{
    static const char* const Fits[] = { "pillarbox", "stretch" };
    static const bool stretch = Config::getChoice("fit_4_3", Fits, 2, 0) == 1;
    const uint32_t displayW = displayWidth(), displayH = displayHeight();
    if (stretch || !width || !height || uint64_t(width) * displayH == uint64_t(height) * displayW)
        return Rect{ 0, 0, int(displayW), int(displayH) };
    if (uint64_t(width) * displayH > uint64_t(height) * displayW)
    {
        const int h = int(uint64_t(displayW) * height / width) & ~1;
        const int y = (int(displayH) - h) / 2;
        return Rect{ 0, y, int(displayW), y + h };
    }
    const int w = int(uint64_t(displayH) * width / height) & ~1;
    const int x = (int(displayW) - w) / 2;
    return Rect{ x, 0, x + w, int(displayH) };
}

// ---- Direct3D frames -----------------------------------------------------------------------------------------------

void Device::Impl::destroy(const Pending& p)
{
    if (p.kind == 0)
    {
        Texture* t = static_cast<Texture*>(p.object);
        if (early)
            earlyForget(t, &t->earlyQueued);
        if (t->name || t->versions[1] || t->versions[2] || t->versions[3])
        {
            LockGuard guard(garbageLock);
            if (t->name)
                garbageTextures.push_back(t->name);
            for (uint32_t v = 1; v < Texture::VersionCount; ++v)
                if (t->versions[v])
                    garbageTextures.push_back(t->versions[v]);
        }
        delete t;
    }
    else if (p.kind == 1)
    {
        Depth* d = static_cast<Depth*>(p.object);
        if (d->name || d->auxName)
        {
            LockGuard guard(garbageLock);
            if (d->name)
                garbageRenderbuffers.push_back(d->name);
            if (d->auxName)
                garbageRenderbuffers.push_back(d->auxName);
        }
        delete d;
    }
    else
    {
        Buffer* b = static_cast<Buffer*>(p.object);
        if (early)
            earlyForget(b, &b->earlyQueued);
        {
            LwLockGuard guard(buffersLock);
            buffers.erase(uintptr_t(b->data));
        }
        if (b->name)
        {
            LockGuard guard(garbageLock);
            garbageBuffers.push_back(b->name);
        }
        if (worldBatch)
        {
            LockGuard guard(garbageLock);
            freedRanges.emplace_back(uintptr_t(b->data), uintptr_t(b->data) + b->size);
        }
        free(b->data);
        delete b;
    }
}

void Device::Impl::freeReleases()
{
    const uint32_t done = completed.load(std::memory_order_acquire);
    size_t kept = 0;
    for (size_t i = 0; i < releases.size(); ++i)
    {
        if (releases[i].after <= done)
            destroy(releases[i]);
        else
            releases[kept++] = releases[i];
    }
    releases.resize(kept);
}

render::Frame* Device::beginFrame(uint32_t width, uint32_t height)
{
    Impl& impl = *m_impl;
    const uint32_t index = impl.lastIndex + 1;
    Slot& s = impl.slots[index % Slots];
    {
        LockGuard guard(impl.lock);
        if (s.inFlight)
        {
            const bool timed = perf::hitch();
            const uint32_t start = timed ? perf::now() : 0;
            while (s.inFlight)
                impl.slotFree.wait();
            if (timed)
                perf::event(perf::EventFenceWaitUs, perf::now() - start);
        }
    }
    impl.freeReleases();

    if (!s.offscreen || s.offscreen->desc.width != width || s.offscreen->desc.height != height)
    {
        if (s.offscreen)
            release(s.offscreen);
        render::TextureDesc desc = { texture::FormatARGB8888, 1, false, true, uint16_t(width), uint16_t(height) };
        s.offscreen = static_cast<Texture*>(createTexture(desc));
    }

    impl.lastIndex = index;
    render::Frame& f = s.frame;
    f.index = index;
    f.width = uint16_t(width);
    f.height = uint16_t(height);
    f.scenes = s.scenes.data();
    f.sceneCount = 0;
    f.sceneCapacity = uint32_t(s.scenes.size());
    f.draws = s.draws.data();
    f.drawCount = 0;
    f.drawCapacity = uint32_t(s.draws.size());
    f.viewports = s.viewports.data();
    f.viewportCount = 0;
    f.viewportCapacity = uint32_t(s.viewports.size());
    f.constants = s.constants.data();
    f.constantCount = 0;
    f.constantCapacity = uint32_t(s.constants.size());
    f.vertices = s.vertices;
    f.vertexBytes = 0;
    f.vertexCapacity = SlotVertexBytes;
    f.resolve = nullptr;
    f.commands = nullptr;
    f.commandCount = 0;
    f.uploads = false;
    f.msaaSamples = 1;
    return &f;
}

void Device::submitFrame(render::Frame* frame, uint32_t vblanks)
{
    Impl& impl = *m_impl;
    Slot& s = impl.slots[frame->index % Slots];
    LockGuard guard(impl.lock);
    s.vblanks = vblanks;
    s.inFlight = true;
    if (s.offscreen)
        s.offscreen->lastUse = frame->index;
    // beginFrame waited for the slot, so the queue has room.
    impl.jobs[(impl.jobFirst + impl.jobCount) % Slots] = frame;
    ++impl.jobCount;
    if (impl.pipeline)
    {
        if (impl.pipePreResolve)
        {
            s.preResolved.store(false, std::memory_order_relaxed);
            {
                LockGuard prGuard(impl.pipeResolveMutex);
                impl.pipeResolveQueue.push_back(frame);
                impl.pipeResolveWake.signal();
            }
        }
        impl.auxWake.signal();
    }
    else
    {
        impl.wake.signal();
    }
    if (impl.split)
    {
        // The planner resolves it now, while the render thread may still replay the frame before.
        LockGuard splitGuard(impl.splitMutex);
        impl.splitResolveQueue.push_back(frame);
        impl.splitStart.signal();
    }
}

uint32_t Device::completedFrame()
{
    return m_impl->completed.load(std::memory_order_acquire);
}

uint32_t Device::lastBegunFrame() const
{
    return m_impl->lastIndex;
}

void Device::usePrograms(const char* path)
{
    // The render thread loads the list and links its programs (warmPrograms) before it takes the first frame.
    if (!path || !*path)
        return;
    LockGuard guard(m_impl->lock);
    m_impl->programListRequest = path;
    m_impl->programWarmPending.store(true);
    m_impl->wake.signal();
}

render::TextureStorage* Device::createTexture(const render::TextureDesc& desc)
{
    Texture* t = new Texture();
    t->desc = desc;
    if (desc.target)
        return t;
    const uint32_t levels = std::min<uint32_t>(desc.levels ? desc.levels : 1, 16);
    uint32_t offset = 0;
    for (uint32_t level = 0; level < levels; ++level)
    {
        t->levelOffsets[level] = offset;
        offset += texture::levelBytes(desc.format, desc.width, desc.height, level);
    }
    t->faceBytes = alignUp(offset, 16);
    t->source.assign(size_t(t->faceBytes) * (desc.cube ? 6 : 1), 0);
    return t;
}

void Device::writeTexture(render::TextureStorage* storage, uint32_t face, uint32_t level, const void* data,
                          uint32_t pitch)
{
    Texture* t = static_cast<Texture*>(storage);
    const render::TextureDesc& d = t->desc;
    if (d.target || level >= d.levels || level >= 16 || face >= (d.cube ? 6u : 1u))
        return;
    const uint32_t rowBytes = texture::levelPitch(d.format, d.width, level);
    const uint32_t rows = texture::levelBytes(d.format, d.width, d.height, level) / (rowBytes ? rowBytes : 1);
    uint8_t* out = t->source.data() + face * t->faceBytes + t->levelOffsets[level];
    if (pitch == rowBytes)
        memcpy(out, data, size_t(rowBytes) * rows);
    else
        for (uint32_t y = 0; y < rows; ++y)
            memcpy(out + size_t(y) * rowBytes, static_cast<const uint8_t*>(data) + size_t(y) * pitch, rowBytes);
    if (!d.cube)
        t->levelAlpha[level].store(texture::minAlpha(d.format, d.width, d.height, level, data, pitch),
                                   std::memory_order_relaxed);
    if (perf::timed())
    {
        perf::upload(perf::UploadLevels, 1);
        perf::upload(perf::UploadBytes, texture::levelBytes(d.format, d.width, d.height, level));
    }
    t->writes.fetch_add(1, std::memory_order_release);
    t->lastWriteMs.store(uint32_t(SDL_GetTicks()), std::memory_order_relaxed);
    if (m_impl->early)
        m_impl->earlyQueueTexture(t);
}

void Device::readTexture(const render::TextureStorage* storage, uint32_t face, uint32_t level, void* data,
                         uint32_t pitch)
{
    const Texture* t = static_cast<const Texture*>(storage);
    const render::TextureDesc& d = t->desc;
    if (level >= d.levels || level >= 16 || face >= (d.cube ? 6u : 1u))
        return;
    const uint32_t rowBytes = texture::levelPitch(d.format, d.width, level);
    const uint32_t rows = texture::levelBytes(d.format, d.width, d.height, level) / (rowBytes ? rowBytes : 1);
    if (d.target)
    {
        // Render targets live on the GPU only.
        static bool logged = false;
        if (!logged)
            logInfo("gles: a render target is read back: black");
        logged = true;
        for (uint32_t y = 0; y < rows; ++y)
            memset(static_cast<uint8_t*>(data) + size_t(y) * pitch, 0, rowBytes);
        return;
    }
    const uint8_t* in = t->source.data() + face * t->faceBytes + t->levelOffsets[level];
    for (uint32_t y = 0; y < rows; ++y)
        memcpy(static_cast<uint8_t*>(data) + size_t(y) * pitch, in + size_t(y) * rowBytes, rowBytes);
}

void Device::copyTexture(render::TextureStorage* to, const render::TextureStorage* from)
{
    Texture* dst = static_cast<Texture*>(to);
    const Texture* src = static_cast<const Texture*>(from);
    if (dst->desc.target || src->desc.target || dst->source.size() != src->source.size())
        return;
    memcpy(dst->source.data(), src->source.data(), dst->source.size());
    for (uint32_t level = 0; level < 16; ++level)
        dst->levelAlpha[level].store(src->levelAlpha[level].load(std::memory_order_relaxed), std::memory_order_relaxed);
    dst->writes.fetch_add(1, std::memory_order_release);
    dst->lastWriteMs.store(uint32_t(SDL_GetTicks()), std::memory_order_relaxed);
    if (m_impl->early)
        m_impl->earlyQueueTexture(dst);
}

// The CPU copy is written at once (a copy of the Direct3D bytes); decoding and uploading happen on the render thread.
uint32_t Device::writeTextureAsync(render::TextureStorage* texture, uint32_t face, uint32_t level, const void* data,
                                   uint32_t pitch)
{
    writeTexture(texture, face, level, data, pitch);
    return 0;
}

uint32_t Device::copyTextureAsync(render::TextureStorage* to, const render::TextureStorage* from)
{
    copyTexture(to, from);
    return 0;
}

bool Device::uploadDone(uint32_t ticket)
{
    (void)ticket;
    return true;
}

void Device::waitUpload(uint32_t ticket)
{
    (void)ticket;
}

render::DepthStorage* Device::createDepth(uint32_t width, uint32_t height, uint32_t samples)
{
    (void)samples;      // no multisampling
    Depth* d = new Depth();
    d->width = uint16_t(width);
    d->height = uint16_t(height);
    return d;
}

render::BufferStorage* Device::createBuffer(uint32_t size)
{
    Buffer* b = new Buffer();
    b->size = size;
    b->data = aligned_alloc(16, alignUp(size ? size : 1, 16));
    if (!b->data)
    {
        delete b;
        return nullptr;
    }
    b->createdMs = uint32_t(SDL_GetTicks());
    {
        LwLockGuard guard(m_impl->buffersLock);
        m_impl->buffers[uintptr_t(b->data)] = b;
    }
    if (m_impl->early && m_impl->staticBuffers)
    {
        std::lock_guard<std::mutex> guard(m_impl->earlyMutex);
        m_impl->earlyQueue.push_back(Impl::EarlyItem{ b, true });
        b->earlyQueued = true;
        m_impl->earlyCount.fetch_add(1, std::memory_order_relaxed);
    }
    return b;
}

void Device::release(render::TextureStorage* texture)
{
    if (texture)
        m_impl->releases.push_back(Pending{ 0, texture, m_impl->lastIndex + 1 });
}

void Device::release(render::DepthStorage* depth)
{
    if (depth)
        m_impl->releases.push_back(Pending{ 1, depth, m_impl->lastIndex + 1 });
}

void Device::release(render::BufferStorage* buffer)
{
    if (buffer)
        m_impl->releases.push_back(Pending{ 2, buffer, m_impl->lastIndex + 1 });
}

}}
