#pragma once

#include <gx2/shaders.h>

namespace WiiU::GX2ShaderCompiler {

// CafeGLSL is resolved dynamically so the renderer has no link-time dependency.
// The glslcompiler.rpl must be present in the Aroma system library path.
bool Initialize();
void Shutdown();

struct Program {
    GX2VertexShader* vertex = nullptr;
    GX2PixelShader* pixel = nullptr;
};

bool Compile(const char* vertexSource, const char* pixelSource, Program& out,
             char* diagnostic, unsigned diagnosticCapacity);
void Free(Program& program);

} // namespace WiiU::GX2ShaderCompiler

