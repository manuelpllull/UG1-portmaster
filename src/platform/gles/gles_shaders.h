#ifndef PLATFORM_GLES_SHADERS_H_
#define PLATFORM_GLES_SHADERS_H_

// GLSL ES 1.00 sources of the Direct3D frame programs (platform/render.h), translated from shaders/*.cg.

#include <platform/render.h>
#include <cstdint>
#include <string>

namespace pf { namespace gles {

// ubo: GLSL ES 3.00 with the program's constants in a std140 block (VertexConstants or FragmentConstants) laid out
// as its render::*Constants struct; else GLSL ES 1.00 with one uniform per field.
std::string vertexSource(render::VertexProgram program, bool ubo);
// variant: 0 plain, 1 alpha test, 2.. the blend factor outputs 1.. (render::FactorOutput).
std::string clipVertexSource(render::VertexProgram program);
std::string fragmentSource(render::FragmentProgram program, uint32_t variant, bool ubo);
// The sampler of a unit is a cube sampler.
bool cubeSampler(render::FragmentProgram program, uint32_t unit);

}}

#endif
