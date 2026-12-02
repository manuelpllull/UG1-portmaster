// GLSL ES 1.00 versions of the Cg programs in shaders/ (the Vita's), one source per program with the same variant
// defines: SCREEN, PROJ, TEX, TAPS, FACTOR, ATEST. Names of inputs and uniforms are those of platform/render.h.
//
// Positions leave every vertex program in Direct3D clip space and go through gl(): the half-pixel offset of Direct3D
// pixel centres (uPixel = 1 / viewport size), y negated (render targets hold Direct3D row 0 first, so v = 0 is
// the top row as in Direct3D textures) and z from [0, w] to [-w, w].

#include "gles_shaders.h"
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace pf { namespace gles {

namespace
{

const char* const VertexHeader = R"(
uniform vec2 uPixel;
vec4 gl(vec4 p)
{
    return vec4(p.x + uPixel.x * p.w, -p.y + uPixel.y * p.w, 2.0 * p.z - p.w, p.w);
}
vec4 transform(vec3 p, vec4 m[4])
{
    return p.x * m[0] + p.y * m[1] + p.z * m[2] + m[3];
}
)";

const char* const FragmentHeader = R"(
#ifdef GL_FRAGMENT_PRECISION_HIGH
#define HP highp
#else
#define HP mediump
#endif
precision mediump float;
#define saturate(x) clamp(x, 0.0, 1.0)
uniform HP vec4 uAlphaTest;
#ifdef ATEST
#define ALPHA_TEST(a) if (uAlphaTest.x * saturate(a) < uAlphaTest.y) discard;
#else
#define ALPHA_TEST(a)
#endif
)";

// ---- Vertex programs ----------------------------------------------------------------------------------------------

const char* const FixedVertex = R"(
attribute vec4 aPosition;
attribute vec4 aColor;
attribute vec4 aTex0;
#ifdef SCREEN
uniform vec4 uScreen;
#else
uniform vec4 uWvp[4];
#endif
uniform vec4 uTexMatrix[4];
uniform vec4 uTexPad;
uniform vec4 uDiffuseMask;
uniform vec4 uFactorMask;
uniform vec4 uFactor;
varying vec4 vColor;
varying highp vec3 vTex0;
void main()
{
#ifdef SCREEN
    // Window coordinates and 1/w back to clip space, so the attributes keep their perspective.
    float w = 1.0 / aPosition.w;
    gl_Position = gl(vec4((aPosition.x * uScreen.x + uScreen.z) * w, (aPosition.y * uScreen.y + uScreen.w) * w,
                          aPosition.z * w, w));
#else
    gl_Position = gl(transform(aPosition.xyz, uWvp));
#endif
    vec4 t = aTex0 + uTexPad;
    vTex0 = (t.x * uTexMatrix[0] + t.y * uTexMatrix[1] + t.z * uTexMatrix[2] + t.w * uTexMatrix[3]).xyz;
    vColor = mix(vec4(1.0), aColor.zyxw, uDiffuseMask) * mix(vec4(1.0), uFactor, uFactorMask);
}
)";

const char* const WorldVertex = R"(
attribute vec4 aPosition;
attribute vec4 aColor;
attribute vec4 aTex0;
uniform vec4 uWvp[4];
uniform vec4 uTextureOffset;
varying vec4 vColor;
#ifdef PROJ
varying highp vec4 vTex0;
#else
varying highp vec2 vTex0;
#endif
void main()
{
    gl_Position = gl(transform(aPosition.xyz, uWvp));
    vColor = aColor.zyxw;
#ifdef PROJ
    vTex0 = aTex0 + uTextureOffset;
#else
    vTex0 = aTex0.xy + uTextureOffset.xy;
#endif
}
)";

const char* const WorldHeadlightVertex = R"(
attribute vec4 aPosition;
attribute vec4 aColor;
attribute vec4 aTex0;
uniform vec4 uWvp[4];
uniform vec4 uHeadlightWvp[4];
uniform vec4 uTextureOffset;
varying vec4 vColor;
varying highp vec2 vTex0;
varying highp vec3 vTex1;
varying highp vec2 vTex2;
void main()
{
    gl_Position = gl(transform(aPosition.xyz, uWvp));
    vec4 tp = transform(aPosition.xyz, uHeadlightWvp);
    vColor = aColor.zyxw;
    vTex0 = aTex0.xy + uTextureOffset.xy;
    vTex1 = tp.xyw;
    vTex2 = vec2(tp.w * 0.005 + 0.5, 0.0);
}
)";

const char* const WorldReflectVertex = R"(
attribute vec4 aPosition;
attribute vec4 aColor;
attribute vec4 aTex0;
uniform vec4 uWvp[4];
varying vec4 vColor;
varying highp vec2 vTex0;
varying highp vec3 vTex1;
void main()
{
    vec4 p = transform(aPosition.xyz, uWvp);
    gl_Position = gl(p);
    vColor = aColor.zyxw;
    vTex0 = aTex0.xy;
    vTex1 = vec3((p.x + p.w) * 0.5, (p.w - p.y) * 0.5, p.w);
}
)";

const char* const WorldHeadlightReflectVertex = R"(
attribute vec4 aPosition;
attribute vec4 aColor;
attribute vec4 aTex0;
uniform vec4 uWvp[4];
uniform vec4 uHeadlightWvp[4];
varying vec4 vColor;
varying highp vec2 vTex0;
varying highp vec3 vTex1;
varying highp vec3 vTex2;
varying highp vec2 vTex3;
void main()
{
    vec4 p = transform(aPosition.xyz, uWvp);
    vec4 tp = transform(aPosition.xyz, uHeadlightWvp);
    gl_Position = gl(p);
    vColor = aColor.zyxw;
    vTex0 = aTex0.xy;
    vTex1 = tp.xyw;
    vTex3 = vec2(tp.w * 0.005 + 0.5, 0.0);
    vTex2 = vec3((p.x + p.w) * 0.5, (p.w - p.y) * 0.5, p.w);
}
)";

const char* const WorldBoneVertex = R"(
attribute vec4 aPosition;
attribute vec4 aNormal;
attribute vec4 aTex0;
attribute vec4 aWeight;
attribute vec4 aIndex;
uniform vec4 uWvp[4];
uniform vec4 uLocalEyePos;
uniform vec4 uHarmonic[10];
uniform vec4 uDiffuseMin;
uniform vec4 uDiffuseRange;
uniform vec4 uBones[64];
varying vec4 vColor;
varying highp vec2 vTex0;
vec4 bone(vec4 p, int i)
{
    return p.x * uBones[i] + p.y * uBones[i + 1] + p.z * uBones[i + 2] + p.w * uBones[i + 3];
}
void main()
{
    vec4 position = vec4(aPosition.xyz, 1.0);
    // Indices rounded to whole numbers and clamped to the 16 matrices; a bone of weight 0 adds nothing.
    vec3 index = clamp(floor(aIndex.xyz + 0.5), 0.0, 15.0);
    int i0 = int(index.x) * 4;
    int i1 = int(index.y) * 4;
    int i2 = int(index.z) * 4;
    vec4 p = aWeight.x != 0.0 ? bone(position, i0) * aWeight.x : vec4(0.0);
    p += aWeight.y != 0.0 ? bone(position, i1) * aWeight.y : vec4(0.0);
    p += aWeight.z != 0.0 ? bone(position, i2) * aWeight.z : vec4(0.0);

    // The normal goes through the first matrix only.
    vec3 n = aNormal.x * uBones[i0].xyz + aNormal.y * uBones[i0 + 1].xyz + aNormal.z * uBones[i0 + 2].xyz;

    vec3 view = uLocalEyePos.xyz - p.xyz;
    view *= inversesqrt(dot(view, view));
    vec4 scale = uDiffuseMin + dot(view, n) * uDiffuseRange;

    vec4 c = uHarmonic[0] + uHarmonic[1] * (n.x * n.x) + uHarmonic[2] * (n.y * n.y) + uHarmonic[3] * (n.z * n.z)
           + uHarmonic[4] * (n.x * n.y) + uHarmonic[5] * (n.z * n.x) + uHarmonic[6] * (n.y * n.z)
           + uHarmonic[7] * n.x + uHarmonic[8] * n.y + uHarmonic[9] * n.z;
    c *= scale;
    c.w = scale.w;
    vColor = clamp(c, 0.0, 1.0);

    gl_Position = gl(p.x * uWvp[0] + p.y * uWvp[1] + p.z * uWvp[2] + p.w * uWvp[3]);
    vTex0 = aTex0.xy;
}
)";

const char* const CarVertex = R"(
attribute vec4 aPosition;
attribute vec4 aNormal;
attribute vec4 aTex0;
uniform vec4 uWvp[4];
uniform vec4 uWorldView[4];
uniform vec4 uLocalEyePos;
uniform vec4 uHarmonic[10];
uniform vec4 uDiffuseMin;
uniform vec4 uDiffuseRange;
uniform vec4 uSpecularMin;
uniform vec4 uSpecularRange;
uniform vec4 uPowers;
varying vec4 vDiffuse;
varying vec4 vSpecular;
varying highp vec2 vTex0;
varying highp vec3 vTex1;
vec4 harmonic(vec3 n)
{
    return uHarmonic[0] + uHarmonic[1] * (n.x * n.x) + uHarmonic[2] * (n.y * n.y) + uHarmonic[3] * (n.z * n.z)
         + uHarmonic[4] * (n.x * n.y) + uHarmonic[5] * (n.z * n.x) + uHarmonic[6] * (n.y * n.z)
         + uHarmonic[7] * n.x + uHarmonic[8] * n.y + uHarmonic[9] * n.z;
}
void main()
{
    vec3 position = aPosition.xyz;
    vec3 normal = aNormal.xyz;
    gl_Position = gl(transform(position, uWvp));
    vTex0 = aTex0.xy;

    vec3 view = uLocalEyePos.xyz - position;
    view *= inversesqrt(dot(view, view));
    float vdotn = max(0.01, dot(view, normal));
    float spec = pow(vdotn, uPowers.x);
    float env = pow(vdotn, uPowers.y);
    vec4 diffuseScale = uDiffuseMin + vdotn * uDiffuseRange;
    vec4 specularScale = uSpecularMin + spec * uSpecularRange;

    vec4 d = harmonic(normal) * diffuseScale;
    d.w = diffuseScale.w;
    vDiffuse = clamp(d * 0.5, 0.0, 1.0);

    vec3 r = 2.0 * vdotn * normal - view;
    vTex1 = r.x * uWorldView[0].xyz + r.y * uWorldView[1].xyz + r.z * uWorldView[2].xyz;

    vec4 s = harmonic(r);
    // pow(0, 0) is 1 and pow(0, p > 0) is 0.
    float specularW = clamp(s.w, 0.0, 1.0);
    float lum = specularW > 0.0 ? pow(specularW, uPowers.x) : (uPowers.x == 0.0 ? 1.0 : 0.0);
    vSpecular = clamp(vec4(s.xyz * lum * specularScale.xyz * 0.5, env), 0.0, 1.0);
}
)";

const char* const FilterVertex = R"(
attribute vec4 aPosition;
attribute vec4 aTex0;
attribute vec4 aTex1;
attribute vec4 aTex2;
attribute vec4 aTex3;
varying highp vec2 vTex0;
varying highp vec2 vTex1;
varying highp vec2 vTex2;
varying highp vec2 vTex3;
void main()
{
    gl_Position = gl(vec4(aPosition.xyz, 1.0));
    vTex0 = aTex0.xy;
    vTex1 = aTex1.xy;
    vTex2 = aTex2.xy;
    vTex3 = aTex3.xy;
}
)";

const char* const ClearVertex = R"(
attribute vec4 aPosition;
void main()
{
    gl_Position = gl(vec4(aPosition.xyz, 1.0));
}
)";

// ---- Fragment programs --------------------------------------------------------------------------------------------

const char* const FixedFragment = R"(
varying vec4 vColor;
varying highp vec3 vTex0;
uniform sampler2D uTex0;
uniform vec4 uTextureMask;
uniform vec4 uScale;
uniform vec4 uAddMask;
void main()
{
#if defined(PROJ)
    vec4 t = texture2DProj(uTex0, vTex0);
#elif defined(TEX)
    vec4 t = texture2D(uTex0, vTex0.xy);
#endif
#if defined(PROJ) || defined(TEX)
    vec4 c = mix(vec4(1.0), t, uTextureMask) * vColor * uScale + t * uAddMask;
#else
    vec4 c = vColor * uScale;
#endif
    ALPHA_TEST(c.a)
    gl_FragColor = c;
}
)";

const char* const WorldFragment = R"(
varying vec4 vColor;
#ifdef PROJ
varying highp vec4 vTex0;
#else
varying highp vec2 vTex0;
#endif
uniform sampler2D uTex0;
void main()
{
#ifdef PROJ
    vec4 c = texture2DProj(uTex0, vTex0.xyw) * vColor * 2.0;
#else
    vec4 c = texture2D(uTex0, vTex0) * vColor * 2.0;
#endif
    ALPHA_TEST(c.a)
    gl_FragColor = c;
}
)";

const char* const WorldHeadlightFragment = R"(
varying vec4 vColor;
varying highp vec2 vTex0;
varying highp vec3 vTex1;
varying highp vec2 vTex2;
uniform sampler2D uTex0;
uniform sampler2D uTex1;
uniform sampler2D uTex2;
uniform vec4 uHeadlightColor;
void main()
{
    vec4 t = texture2D(uTex0, vTex0);
    vec4 h = texture2DProj(uTex1, vTex1);
    vec4 k = texture2D(uTex2, vTex2);
    vec4 c;
    c.rgb = (h.rgb * k.rgb * uHeadlightColor.rgb + vColor.rgb) * t.rgb * 2.0;
    c.a = t.a * vColor.a * 2.0;
    ALPHA_TEST(c.a)
    gl_FragColor = c;
}
)";

const char* const WorldReflectFragment = R"(
varying vec4 vColor;
varying highp vec2 vTex0;
varying highp vec3 vTex1;
uniform sampler2D uTex0;
uniform sampler2D uTex1;
void main()
{
    vec4 t = texture2D(uTex0, vTex0);
    vec4 r = texture2DProj(uTex1, vTex1);
#ifdef ATEST
    if (uAlphaTest.x < uAlphaTest.y)
        discard;
#endif
    gl_FragColor = vec4(t.rgb * vColor.rgb * 2.0 + vColor.a * t.a * r.rgb, 1.0);
}
)";

const char* const WorldHeadlightReflectFragment = R"(
varying vec4 vColor;
varying highp vec2 vTex0;
varying highp vec3 vTex1;
varying highp vec3 vTex2;
varying highp vec2 vTex3;
uniform sampler2D uTex0;
uniform sampler2D uTex1;
uniform sampler2D uTex2;
uniform sampler2D uTex3;
uniform vec4 uHeadlightColor;
void main()
{
    vec4 t = texture2D(uTex0, vTex0);
    vec4 h = texture2DProj(uTex1, vTex1);
    vec4 k = texture2D(uTex2, vTex3);
    vec4 r = texture2DProj(uTex3, vTex2);
    vec3 diffuse = (h.rgb * k.rgb * uHeadlightColor.rgb + vColor.rgb) * t.rgb;
#ifdef ATEST
    if (uAlphaTest.x < uAlphaTest.y)
        discard;
#endif
    gl_FragColor = vec4(diffuse * 2.0 + t.a * vColor.a * r.rgb, 1.0);
}
)";

const char* const CarFragment = R"(
varying vec4 vDiffuse;
varying vec4 vSpecular;
varying highp vec2 vTex0;
varying highp vec3 vTex1;
uniform sampler2D uTex0;
uniform samplerCube uTex1;
uniform vec4 uEnvmapMin;
uniform vec4 uEnvmapRange;
void main()
{
    vec4 d = texture2D(uTex0, vTex0) * vDiffuse;
    vec4 e = textureCube(uTex1, vTex1);
    vec3 envmap = e.rgb * (2.0 * (uEnvmapMin.rgb + vSpecular.w * uEnvmapRange.rgb));
    vec4 c = 2.0 * d;
    c.rgb += 2.0 * d.a * (vSpecular.rgb + 2.0 * envmap);
    ALPHA_TEST(c.a)
    gl_FragColor = c;
}
)";

const char* const FilterFragment = R"(
varying highp vec2 vTex0;
varying highp vec2 vTex1;
varying highp vec2 vTex2;
varying highp vec2 vTex3;
uniform sampler2D uTex0;
uniform sampler2D uTex1;
uniform sampler2D uTex2;
uniform sampler2D uTex3;
uniform vec4 uWeights[4];
uniform HP vec4 uBlendFactor;
void main()
{
#if FACTOR == 1
    gl_FragColor = uBlendFactor;
#else
    vec4 c = texture2D(uTex0, vTex0) * uWeights[0];
#if TAPS > 1
    c += texture2D(uTex1, vTex1) * uWeights[1];
#endif
#if TAPS > 2
    c += texture2D(uTex2, vTex2) * uWeights[2];
#endif
#if TAPS > 3
    c += texture2D(uTex3, vTex3) * uWeights[3];
#endif
    ALPHA_TEST(c.a)
#if FACTOR == 2
    gl_FragColor = vec4(c.rgb, uBlendFactor.a);
#elif FACTOR == 3
    gl_FragColor = saturate(c) * uBlendFactor;
#elif FACTOR == 4
    HP float m = saturate((length(vTex1) - vTex2.x) * vTex2.y);
    HP float s = saturate((uBlendFactor.a - vTex3.x) * vTex3.y);
    gl_FragColor = vec4(c.rgb, s * m * m * (3.0 - 2.0 * m));
#else
    gl_FragColor = c;
#endif
#endif
}
)";

const char* const ClearFragment = R"(
uniform HP vec4 uColor;
void main()
{
    gl_FragColor = uColor;
}
)";

// GLSL ES 3.00 with the constants in a uniform block (uniform buffers): the program's uniforms of fields become
// members of a std140 block named block, in offset order with vec4 padding over gaps, so the block's layout is the
// constant struct's (render.h: every field is vec4 or an array of vec4). In and out replace attribute and varying,
// texture() the texture2D family.
std::string toEs3(const std::string& source, bool fragment, const render::UniformField* fields, uint8_t count,
                  const char* block, const std::string& defines)
{
    // Field names, with uAlphaTest at offset 0 of every fragment block.
    std::vector<render::UniformField> members(fields, fields + count);
    if (fragment)
    {
        bool alpha = false;
        for (const render::UniformField& f : members)
            alpha = alpha || f.offset == 0;
        if (!alpha)
            members.push_back(render::UniformField{ "uAlphaTest", 0, 4 });
    }
    std::sort(members.begin(), members.end(),
              [](const render::UniformField& a, const render::UniformField& b) { return a.offset < b.offset; });
    // Drops the plain declarations of the members ("uniform [precision] vec4 name[n];").
    std::string body;
    size_t start = 0;
    while (start < source.size())
    {
        size_t end = source.find('\n', start);
        if (end == std::string::npos)
            end = source.size();
        const std::string line = source.substr(start, end - start);
        bool member = false;
        if (line.compare(0, 8, "uniform ") == 0 && line.find("vec4") != std::string::npos)
            for (const render::UniformField& f : members)
            {
                const std::string name = f.name;
                const size_t at = line.find(" " + name);
                const char next = at != std::string::npos && at + 1 + name.size() < line.size()
                                ? line[at + 1 + name.size()] : 0;
                member = member || next == ';' || next == '[';
            }
        if (!member)
            body += line + "\n";
        start = end + 1;
    }
    std::string text;
    if (!members.empty())
    {
        text = std::string("layout(std140) uniform ") + block + "\n{\n";
        uint32_t cursor = 0, pads = 0;
        for (const render::UniformField& f : members)
        {
            if (f.offset > cursor)
                text += "    highp vec4 uPad" + std::to_string(pads++) + "[" + std::to_string((f.offset - cursor) / 4)
                      + "];\n";
            text += std::string("    highp vec4 ") + f.name;
            if (f.count > 4)
                text += "[" + std::to_string(f.count / 4) + "]";
            text += ";\n";
            cursor = f.offset + f.count;
        }
        text += "};\n";
    }
    const auto replace = [&body](const std::string& from, const std::string& to) {
        for (size_t at = body.find(from); at != std::string::npos; at = body.find(from, at + to.size()))
            body.replace(at, from.size(), to);
    };
    replace("attribute ", "in ");
    replace("varying ", fragment ? "in " : "out ");
    replace("texture2DProj(", "textureProj(");
    replace("texture2D(", "texture(");
    replace("textureCube(", "texture(");
    replace("gl_FragColor", "fragColor");
    return "#version 300 es\n" + defines + text + (fragment ? "out mediump vec4 fragColor;\n" : "") + body;
}

}

std::string vertexSource(render::VertexProgram program, bool ubo)
{
    const char* body = FixedVertex;
    const char* defines = "";
    switch (program)
    {
    case render::VpFixed:                   body = FixedVertex; break;
    case render::VpFixedScreen:             body = FixedVertex; defines = "#define SCREEN 1\n"; break;
    case render::VpWorld:                   body = WorldVertex; break;
    case render::VpWorldProjected:          body = WorldVertex; defines = "#define PROJ 1\n"; break;
    case render::VpWorldHeadlight:          body = WorldHeadlightVertex; break;
    case render::VpWorldReflect:            body = WorldReflectVertex; break;
    case render::VpWorldHeadlightReflect:   body = WorldHeadlightReflectVertex; break;
    case render::VpWorldBone:               body = WorldBoneVertex; break;
    case render::VpCar:                     body = CarVertex; break;
    case render::VpFilter:                  body = FilterVertex; break;
    case render::VpClear:                   body = ClearVertex; break;
    default: break;
    }
    if (ubo)
    {
        const render::VertexProgramInfo& info = render::vertexProgram(program);
        return toEs3(std::string(VertexHeader) + body, false, info.fields, info.fieldCount, "VertexConstants",
                     defines);
    }
    return std::string(defines) + VertexHeader + body;
}

// world_batch_test: world_v and worldreflect_v taking clip-space positions (x, y, z, w), the vertices transformed on
// the CPU; empty for the other programs.
std::string clipVertexSource(render::VertexProgram program)
{
    std::string source;
    std::string from, to;
    if (program == render::VpWorld)
    {
        source = std::string(VertexHeader) + WorldVertex;
        from = "gl_Position = gl(transform(aPosition.xyz, uWvp));";
        to = "gl_Position = gl(aPosition);";
    }
    else if (program == render::VpWorldReflect)
    {
        source = std::string(VertexHeader) + WorldReflectVertex;
        from = "vec4 p = transform(aPosition.xyz, uWvp);";
        to = "vec4 p = aPosition;";
    }
    else
    {
        return std::string();
    }
    const size_t at = source.find(from);
    if (at == std::string::npos)
        return std::string();
    return source.replace(at, from.size(), to);
}

std::string fragmentSource(render::FragmentProgram program, uint32_t variant, bool ubo)
{
    const char* body = FixedFragment;
    std::string defines;
    switch (program)
    {
    case render::FpFixedColor:              body = FixedFragment; break;
    case render::FpFixedTexture:            body = FixedFragment; defines = "#define TEX 1\n"; break;
    case render::FpFixedProjected:          body = FixedFragment; defines = "#define PROJ 1\n"; break;
    case render::FpWorld:
    case render::FpWorldBone:               body = WorldFragment; break;
    case render::FpWorldProjected:          body = WorldFragment; defines = "#define PROJ 1\n"; break;
    case render::FpWorldHeadlight:          body = WorldHeadlightFragment; break;
    case render::FpWorldReflect:            body = WorldReflectFragment; break;
    case render::FpWorldHeadlightReflect:   body = WorldHeadlightReflectFragment; break;
    case render::FpCar:                     body = CarFragment; break;
    case render::FpFilter1:
    case render::FpFilter2:
    case render::FpFilter3:
    case render::FpFilter4:
    {
        char taps[32];
        snprintf(taps, sizeof(taps), "#define TAPS %d\n", int(program - render::FpFilter1) + 1);
        body = FilterFragment;
        defines = taps;
        break;
    }
    case render::FpClear:                   body = ClearFragment; break;
    default: break;
    }
    // Variant 1: the alpha test; 2..: the blend factor outputs (no alpha test).
    if (variant == 1 && program != render::FpClear)
        defines += "#define ATEST 1\n";
    char factor[32];
    snprintf(factor, sizeof(factor), "#define FACTOR %u\n", variant >= 2 ? variant - 1 : 0u);
    defines += factor;
    if (ubo)
    {
        const render::FragmentProgramInfo& info = render::fragmentProgram(program);
        return toEs3(std::string(FragmentHeader) + body, true, info.fields, info.fieldCount, "FragmentConstants",
                     defines);
    }
    return defines + FragmentHeader + body;
}

bool cubeSampler(render::FragmentProgram program, uint32_t unit)
{
    return program == render::FpCar && unit == 1;
}

}}
