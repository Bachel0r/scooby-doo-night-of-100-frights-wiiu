#include "gx2_shader_compiler.h"
#include "native_log.h"

#include <coreinit/dynload.h>
#include <cstring>

namespace WiiU::GX2ShaderCompiler {
namespace {
using InitFn = void (*)();
using CompileVertexFn = GX2VertexShader* (*)(const char*, char*, int, int);
using CompilePixelFn = GX2PixelShader* (*)(const char*, char*, int, int);
using FreeVertexFn = void (*)(GX2VertexShader*);
using FreePixelFn = void (*)(GX2PixelShader*);
using DestroyFn = void (*)();

OSDynLoad_Module g_module = nullptr;
InitFn g_initialize = nullptr;
CompileVertexFn g_compileVertex = nullptr;
CompilePixelFn g_compilePixel = nullptr;
FreeVertexFn g_freeVertex = nullptr;
FreePixelFn g_freePixel = nullptr;
DestroyFn g_destroy = nullptr;
bool g_initialized = false;

template <typename Fn>
bool FindFunction(const char* name, Fn& function)
{
    void* address = nullptr;
    if (OSDynLoad_FindExport(g_module, OS_DYNLOAD_EXPORT_FUNC, name, &address) != OS_DYNLOAD_OK) {
        return false;
    }
    function = reinterpret_cast<Fn>(address);
    return function != nullptr;
}

void ClearFunctions()
{
    g_initialize = nullptr;
    g_compileVertex = nullptr;
    g_compilePixel = nullptr;
    g_freeVertex = nullptr;
    g_freePixel = nullptr;
    g_destroy = nullptr;
}
} // namespace

bool Initialize()
{
    if (g_initialized) {
        return true;
    }

    WiiUNativeLog("CafeGLSL: acquiring the module (own package or system)");
    OSDynLoad_Error result = OSDynLoad_Acquire("glslcompiler", &g_module);
    if (result != OS_DYNLOAD_OK) {
        WiiUNativeLog("CafeGLSL: system module unavailable (%d), trying sd:/wiiu/libs/glslcompiler.rpl",
                      static_cast<int>(result));
        result = OSDynLoad_Acquire("~/wiiu/libs/glslcompiler.rpl", &g_module);
    }
    if (result != OS_DYNLOAD_OK) {
        WiiUNativeLog("CafeGLSL: module load FAILED (%d)", static_cast<int>(result));
        g_module = nullptr;
        return false;
    }

    if (!FindFunction("InitGLSLCompiler", g_initialize) ||
        !FindFunction("CompileVertexShader", g_compileVertex) ||
        !FindFunction("CompilePixelShader", g_compilePixel) ||
        !FindFunction("FreeVertexShader", g_freeVertex) ||
        !FindFunction("FreePixelShader", g_freePixel) ||
        !FindFunction("DestroyGLSLCompiler", g_destroy)) {
        WiiUNativeLog("CafeGLSL: required export missing");
        ClearFunctions();
        OSDynLoad_Release(g_module);
        g_module = nullptr;
        return false;
    }

    WiiUNativeLog("CafeGLSL: module and exports ready");
    g_initialize();
    g_initialized = true;
    return true;
}

void Shutdown()
{
    if (!g_initialized) {
        return;
    }

    g_destroy();
    OSDynLoad_Release(g_module);
    g_module = nullptr;
    g_initialized = false;
    ClearFunctions();
}

bool Compile(const char* vertexSource, const char* pixelSource, Program& out,
             char* diagnostic, unsigned diagnosticCapacity)
{
    out = {};
    if (diagnostic != nullptr && diagnosticCapacity != 0) {
        diagnostic[0] = '\0';
    }
    if (!g_initialized || vertexSource == nullptr || pixelSource == nullptr) {
        WiiUNativeLog("CafeGLSL: compile rejected (initialized=%u vertex=%p pixel=%p)",
                      g_initialized ? 1u : 0u,
                      static_cast<const void*>(vertexSource),
                      static_cast<const void*>(pixelSource));
        return false;
    }

    char vertexDiagnostic[1024]{};
    out.vertex = g_compileVertex(vertexSource, vertexDiagnostic,
                                 static_cast<int>(sizeof(vertexDiagnostic)), 0);
    if (out.vertex == nullptr) {
        WiiUNativeLog("CafeGLSL: vertex compile FAILED: %s",
                      vertexDiagnostic[0] != '\0' ? vertexDiagnostic : "(no diagnostic)");
        if (diagnostic != nullptr && diagnosticCapacity != 0) {
            std::strncpy(diagnostic, vertexDiagnostic, diagnosticCapacity - 1);
            diagnostic[diagnosticCapacity - 1] = '\0';
        }
        return false;
    }

    char pixelDiagnostic[1024]{};
    out.pixel = g_compilePixel(pixelSource, pixelDiagnostic,
                               static_cast<int>(sizeof(pixelDiagnostic)), 0);
    if (out.pixel == nullptr) {
        WiiUNativeLog("CafeGLSL: pixel compile FAILED: %s",
                      pixelDiagnostic[0] != '\0' ? pixelDiagnostic : "(no diagnostic)");
        if (diagnostic != nullptr && diagnosticCapacity != 0) {
            std::strncpy(diagnostic, pixelDiagnostic, diagnosticCapacity - 1);
            diagnostic[diagnosticCapacity - 1] = '\0';
        }
        Free(out);
        return false;
    }
    WiiUNativeLog("CafeGLSL: shader pair compiled");
    return true;
}

void Free(Program& program)
{
    if (program.vertex != nullptr && g_freeVertex != nullptr) {
        g_freeVertex(program.vertex);
    }
    if (program.pixel != nullptr && g_freePixel != nullptr) {
        g_freePixel(program.pixel);
    }
    program = {};
}

} // namespace WiiU::GX2ShaderCompiler

