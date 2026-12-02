#ifndef PLATFORM_GLES_API_H_
#define PLATFORM_GLES_API_H_

// The OpenGL ES 2.0 entry points the device uses, loaded through SDL_GL_GetProcAddress once a context is current
// (render thread). Nothing links against libGLESv2: the system's library is the one SDL loads.

#include <SDL_opengles2.h>
#include <cstdint>

#ifndef GL_SYNC_GPU_COMMANDS_COMPLETE
typedef struct __GLsync* GLsync;
#endif

namespace pf { namespace gles {

#define NFSU_GL_FUNCTIONS(X) \
    X(ActiveTexture, ACTIVETEXTURE) X(AttachShader, ATTACHSHADER) X(BindAttribLocation, BINDATTRIBLOCATION) \
    X(BindBuffer, BINDBUFFER) X(BindFramebuffer, BINDFRAMEBUFFER) X(BindRenderbuffer, BINDRENDERBUFFER) \
    X(BufferData, BUFFERDATA) X(BufferSubData, BUFFERSUBDATA) X(GenBuffers, GENBUFFERS) X(DeleteBuffers, DELETEBUFFERS) \
    X(BindTexture, BINDTEXTURE) X(BlendFuncSeparate, BLENDFUNCSEPARATE) X(CheckFramebufferStatus, CHECKFRAMEBUFFERSTATUS) \
    X(Clear, CLEAR) X(ClearColor, CLEARCOLOR) X(ClearDepthf, CLEARDEPTHF) X(ColorMask, COLORMASK) \
    X(CompileShader, COMPILESHADER) X(CreateProgram, CREATEPROGRAM) X(CreateShader, CREATESHADER) \
    X(CullFace, CULLFACE) X(DeleteFramebuffers, DELETEFRAMEBUFFERS) X(DeleteProgram, DELETEPROGRAM) \
    X(DeleteRenderbuffers, DELETERENDERBUFFERS) X(DeleteShader, DELETESHADER) X(DeleteTextures, DELETETEXTURES) \
    X(DepthFunc, DEPTHFUNC) X(DepthMask, DEPTHMASK) X(DepthRangef, DEPTHRANGEF) X(Disable, DISABLE) \
    X(DisableVertexAttribArray, DISABLEVERTEXATTRIBARRAY) X(DrawArrays, DRAWARRAYS) X(DrawElements, DRAWELEMENTS) \
    X(Enable, ENABLE) X(EnableVertexAttribArray, ENABLEVERTEXATTRIBARRAY) X(Finish, FINISH) X(Flush, FLUSH) \
    X(FramebufferRenderbuffer, FRAMEBUFFERRENDERBUFFER) X(FramebufferTexture2D, FRAMEBUFFERTEXTURE2D) \
    X(FrontFace, FRONTFACE) X(GenFramebuffers, GENFRAMEBUFFERS) X(GenRenderbuffers, GENRENDERBUFFERS) \
    X(GenTextures, GENTEXTURES) X(GetAttribLocation, GETATTRIBLOCATION) X(GetError, GETERROR) \
    X(GetIntegerv, GETINTEGERV) X(GetProgramInfoLog, GETPROGRAMINFOLOG) X(GetProgramiv, GETPROGRAMIV) \
    X(GetShaderInfoLog, GETSHADERINFOLOG) X(GetShaderiv, GETSHADERIV) X(GetString, GETSTRING) \
    X(GetUniformLocation, GETUNIFORMLOCATION) X(LinkProgram, LINKPROGRAM) X(PixelStorei, PIXELSTOREI) X(ReadPixels, READPIXELS)\
    X(RenderbufferStorage, RENDERBUFFERSTORAGE) X(Scissor, SCISSOR) X(ShaderSource, SHADERSOURCE) \
    X(TexImage2D, TEXIMAGE2D) X(TexParameteri, TEXPARAMETERI) X(TexSubImage2D, TEXSUBIMAGE2D) \
    X(Uniform1f, UNIFORM1F) X(Uniform1i, UNIFORM1I) X(Uniform2f, UNIFORM2F) X(Uniform4fv, UNIFORM4FV) \
    X(UseProgram, USEPROGRAM) X(VertexAttrib4f, VERTEXATTRIB4F) X(VertexAttribPointer, VERTEXATTRIBPOINTER) \
    X(Viewport, VIEWPORT)

struct Api
{
#define NFSU_GL_MEMBER(name, NAME) PFNGL##NAME##PROC name = nullptr;
    NFSU_GL_FUNCTIONS(NFSU_GL_MEMBER)
#undef NFSU_GL_MEMBER
    // GL_EXT_discard_framebuffer: attachments a tile-based GPU need not write back (null without the extension).
    void (GL_APIENTRY* DiscardFramebufferEXT)(GLenum target, GLsizei count, const GLenum* attachments) = nullptr;
    // ES 3 uniform buffers (null on an ES 2 context).
    void (GL_APIENTRY* BindBufferRange)(GLenum target, GLuint index, GLuint buffer, GLintptr offset,
                                        GLsizeiptr size) = nullptr;
    GLuint (GL_APIENTRY* GetUniformBlockIndex)(GLuint program, const GLchar* name) = nullptr;
    void (GL_APIENTRY* UniformBlockBinding)(GLuint program, GLuint index, GLuint binding) = nullptr;
    // ES 3: fences between contexts, framebuffer blits, sampler objects (gles_pipeline; null on ES 2).
    GLsync (GL_APIENTRY* FenceSync)(GLenum condition, GLbitfield flags) = nullptr;
    void (GL_APIENTRY* WaitSync)(GLsync sync, GLbitfield flags, uint64_t timeout) = nullptr;
    GLenum (GL_APIENTRY* ClientWaitSync)(GLsync sync, GLbitfield flags, uint64_t timeout) = nullptr;
    void (GL_APIENTRY* DeleteSync)(GLsync sync) = nullptr;
    void (GL_APIENTRY* BlitFramebuffer)(GLint srcX0, GLint srcY0, GLint srcX1, GLint srcY1, GLint dstX0, GLint dstY0,
                                        GLint dstX1, GLint dstY1, GLbitfield mask, GLenum filter) = nullptr;
    void (GL_APIENTRY* GenSamplers)(GLsizei count, GLuint* samplers) = nullptr;
    void (GL_APIENTRY* DeleteSamplers)(GLsizei count, const GLuint* samplers) = nullptr;
    void (GL_APIENTRY* BindSampler)(GLuint unit, GLuint sampler) = nullptr;
    void (GL_APIENTRY* SamplerParameteri)(GLuint sampler, GLenum name, GLint value) = nullptr;
    // ES 3 vertex array objects; ES 3.2 (or EXT/OES_draw_elements_base_vertex) base vertex draws (gles_static).
    void (GL_APIENTRY* GenVertexArrays)(GLsizei count, GLuint* arrays) = nullptr;
    void (GL_APIENTRY* BindVertexArray)(GLuint array) = nullptr;
    void (GL_APIENTRY* DeleteVertexArrays)(GLsizei count, const GLuint* arrays) = nullptr;
    void (GL_APIENTRY* DrawElementsBaseVertex)(GLenum mode, GLsizei count, GLenum type, const void* indices,
                                               GLint baseVertex) = nullptr;
    // ES 3 program binaries (the program list's cache of linked programs; null on ES 2).
    void (GL_APIENTRY* GetProgramBinary)(GLuint program, GLsizei bufSize, GLsizei* length, GLenum* binaryFormat,
                                         void* binary) = nullptr;
    void (GL_APIENTRY* ProgramBinary)(GLuint program, GLenum binaryFormat, const void* binary, GLsizei length) = nullptr;
    void (GL_APIENTRY* ProgramParameteri)(GLuint program, GLenum name, GLint value) = nullptr;

    // Loads every entry point; false (with the missing name logged) when one is absent.
    bool load();
};

extern Api gl;

}}

#endif
