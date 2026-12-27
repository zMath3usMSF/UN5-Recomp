#include "runtime/gs/gs_gl_backend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_trace.h"
#include "runtime/gs/gs_texreplace.h"
#include "../ps2_video_settings.h"
#include "../ps2_osd.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <smmintrin.h>
#include <intrin.h>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#pragma comment(lib, "opengl32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")
#define PS2GL_APIENTRY __stdcall
#else
#define PS2GL_APIENTRY
#endif

namespace
{
    // ---------------------------------------------------------------- OpenGL 3.3 core (so o que e usado)
    using GLenum = unsigned int;
    using GLuint = unsigned int;
    using GLint = int;
    using GLsizei = int;
    using GLboolean = unsigned char;
    using GLfloat = float;
    using GLbitfield = unsigned int;
    using GLchar = char;
    using GLsizeiptr = std::ptrdiff_t;
    using GLintptr = std::ptrdiff_t;

    constexpr GLenum GL_NO_ERROR = 0;
    constexpr GLenum GL_ZERO = 0;
    constexpr GLenum GL_ONE = 1;
    constexpr GLenum GL_LINES = 0x0001;
    constexpr GLenum GL_TRIANGLES = 0x0004;
    constexpr GLenum GL_NEVER = 0x0200;
    constexpr GLenum GL_GREATER = 0x0204;
    constexpr GLenum GL_GEQUAL = 0x0206;
    constexpr GLenum GL_ALWAYS = 0x0207;
    constexpr GLenum GL_DST_ALPHA = 0x0304;
    constexpr GLenum GL_ONE_MINUS_DST_ALPHA = 0x0305;
    constexpr GLenum GL_CULL_FACE = 0x0B44;
    constexpr GLenum GL_DEPTH_TEST = 0x0B71;
    constexpr GLenum GL_BLEND = 0x0BE2;
    constexpr GLenum GL_SCISSOR_TEST = 0x0C11;
    constexpr GLenum GL_UNPACK_ROW_LENGTH = 0x0CF2;
    constexpr GLenum GL_UNPACK_ALIGNMENT = 0x0CF5;
    constexpr GLenum GL_PACK_ROW_LENGTH = 0x0D02;
    constexpr GLenum GL_PACK_ALIGNMENT = 0x0D05;
    constexpr GLenum GL_TEXTURE_2D = 0x0DE1;
    constexpr GLenum GL_TIME_ELAPSED = 0x88BF;
    constexpr GLenum GL_QUERY_RESULT = 0x8866;
    constexpr GLenum GL_QUERY_RESULT_AVAILABLE = 0x8867;
    constexpr GLenum GL_UNSIGNED_BYTE = 0x1401;
    constexpr GLenum GL_FLOAT = 0x1406;
    constexpr GLenum GL_DEPTH_COMPONENT = 0x1902;
    constexpr GLenum GL_RED = 0x1903;
    constexpr GLenum GL_RGBA = 0x1908;
    constexpr GLenum GL_VENDOR = 0x1F00;
    constexpr GLenum GL_RENDERER = 0x1F01;
    constexpr GLenum GL_VERSION = 0x1F02;
    constexpr GLenum GL_NEAREST = 0x2600;
    constexpr GLenum GL_TEXTURE_MAG_FILTER = 0x2800;
    constexpr GLenum GL_TEXTURE_MIN_FILTER = 0x2801;
    constexpr GLenum GL_TEXTURE_WRAP_S = 0x2802;
    constexpr GLenum GL_TEXTURE_WRAP_T = 0x2803;
    constexpr GLenum GL_FUNC_ADD = 0x8006;
    constexpr GLenum GL_FUNC_SUBTRACT = 0x800A;
    constexpr GLenum GL_FUNC_REVERSE_SUBTRACT = 0x800B;
    constexpr GLenum GL_RGBA8 = 0x8058;
    constexpr GLenum GL_REPEAT = 0x2901;
    constexpr GLenum GL_CLAMP_TO_EDGE = 0x812F;
    constexpr GLenum GL_TEXTURE_MAX_LEVEL = 0x813D;
    constexpr GLenum GL_TEXTURE0 = 0x84C0;
    constexpr GLenum GL_TEXTURE1 = 0x84C1;
    constexpr GLenum GL_R8 = 0x8229;
    constexpr GLenum GL_R32F = 0x822E;
    constexpr GLenum GL_SRC1_ALPHA = 0x8589;
    constexpr GLenum GL_ARRAY_BUFFER = 0x8892;
    constexpr GLenum GL_STREAM_DRAW = 0x88E0;
    constexpr GLenum GL_ONE_MINUS_SRC1_ALPHA = 0x88FB;
    constexpr GLenum GL_FRAGMENT_SHADER = 0x8B30;
    constexpr GLenum GL_VERTEX_SHADER = 0x8B31;
    constexpr GLenum GL_COMPILE_STATUS = 0x8B81;
    constexpr GLenum GL_LINK_STATUS = 0x8B82;
    constexpr GLenum GL_READ_FRAMEBUFFER = 0x8CA8;
    constexpr GLenum GL_DRAW_FRAMEBUFFER = 0x8CA9;
    constexpr GLenum GL_DEPTH_COMPONENT32F = 0x8CAC;
    constexpr GLenum GL_FRAMEBUFFER_COMPLETE = 0x8CD5;
    constexpr GLenum GL_COLOR_ATTACHMENT0 = 0x8CE0;
    constexpr GLenum GL_DEPTH_ATTACHMENT = 0x8D00;
    constexpr GLenum GL_FRAMEBUFFER = 0x8D40;
    constexpr GLbitfield GL_COLOR_BUFFER_BIT = 0x4000;
    constexpr GLenum GL_NONE = 0;
    constexpr GLenum GL_MAX_TEXTURE_SIZE = 0x0D33;
    constexpr GLenum GL_LINEAR = 0x2601;
    constexpr GLenum GL_SYNC_GPU_COMMANDS_COMPLETE = 0x9117;
    constexpr uint64_t GL_TIMEOUT_IGNORED = ~0ull;
    using GLsync = struct Ps2GlSyncObject *;

#define PS2GL_FUNCS(X)                                                                                                  \
    X(GLenum, glGetError, (void))                                                                                        \
    X(void, glGetIntegerv, (GLenum, GLint *))                                                                            \
    X(void, glDrawBuffer, (GLenum))                                                                                      \
    X(void, glReadBuffer, (GLenum))                                                                                      \
    X(GLsync, glFenceSync, (GLenum, GLbitfield))                                                                         \
    X(void, glWaitSync, (GLsync, GLbitfield, uint64_t))                                                                  \
    X(void, glDeleteSync, (GLsync))                                                                                      \
    X(const unsigned char *, glGetString, (GLenum))                                                                      \
    X(void, glEnable, (GLenum))                                                                                          \
    X(void, glDisable, (GLenum))                                                                                         \
    X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                                                                \
    X(void, glScissor, (GLint, GLint, GLsizei, GLsizei))                                                                 \
    X(void, glColorMask, (GLboolean, GLboolean, GLboolean, GLboolean))                                                   \
    X(void, glDepthMask, (GLboolean))                                                                                    \
    X(void, glDepthFunc, (GLenum))                                                                                       \
    X(void, glBlendFuncSeparate, (GLenum, GLenum, GLenum, GLenum))                                                       \
    X(void, glBlendEquationSeparate, (GLenum, GLenum))                                                                   \
    X(void, glGenTextures, (GLsizei, GLuint *))                                                                          \
    X(void, glDeleteTextures, (GLsizei, const GLuint *))                                                                 \
    X(void, glBindTexture, (GLenum, GLuint))                                                                             \
    X(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *))                 \
    X(void, glTexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *))              \
    X(void, glTexParameteri, (GLenum, GLenum, GLint))                                                                    \
    X(void, glPixelStorei, (GLenum, GLint))                                                                              \
    X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))                                      \
    X(void, glActiveTexture, (GLenum))                                                                                   \
    X(void, glGenFramebuffers, (GLsizei, GLuint *))                                                                      \
    X(void, glDeleteFramebuffers, (GLsizei, const GLuint *))                                                             \
    X(void, glBindFramebuffer, (GLenum, GLuint))                                                                         \
    X(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint))                                             \
    X(GLenum, glCheckFramebufferStatus, (GLenum))                                                                        \
    X(void, glBlitFramebuffer, (GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum))             \
    X(void, glGenVertexArrays, (GLsizei, GLuint *))                                                                      \
    X(void, glBindVertexArray, (GLuint))                                                                                 \
    X(void, glGenBuffers, (GLsizei, GLuint *))                                                                           \
    X(void, glBindBuffer, (GLenum, GLuint))                                                                              \
    X(void, glBufferData, (GLenum, GLsizeiptr, const void *, GLenum))                                                    \
    X(void, glBufferSubData, (GLenum, GLintptr, GLsizeiptr, const void *))                                               \
    X(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))                            \
    X(void, glEnableVertexAttribArray, (GLuint))                                                                         \
    X(void, glDrawArrays, (GLenum, GLint, GLsizei))                                                                      \
    X(GLuint, glCreateShader, (GLenum))                                                                                  \
    X(void, glDeleteShader, (GLuint))                                                                                    \
    X(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *))                                     \
    X(void, glCompileShader, (GLuint))                                                                                   \
    X(void, glGetShaderiv, (GLuint, GLenum, GLint *))                                                                    \
    X(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                                                  \
    X(GLuint, glCreateProgram, (void))                                                                                   \
    X(void, glAttachShader, (GLuint, GLuint))                                                                            \
    X(void, glLinkProgram, (GLuint))                                                                                     \
    X(void, glGetProgramiv, (GLuint, GLenum, GLint *))                                                                   \
    X(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                                                 \
    X(void, glUseProgram, (GLuint))                                                                                      \
    X(GLint, glGetUniformLocation, (GLuint, const GLchar *))                                                             \
    X(void, glUniform1i, (GLint, GLint))                                                                                 \
    X(void, glUniform2i, (GLint, GLint, GLint))                                                                          \
    X(void, glUniform3i, (GLint, GLint, GLint, GLint))                                                                   \
    X(void, glUniform4i, (GLint, GLint, GLint, GLint, GLint))                                                            \
    X(void, glUniform1f, (GLint, GLfloat))                                                                               \
    X(void, glUniform2f, (GLint, GLfloat, GLfloat))                                                                      \
    X(void, glUniform3f, (GLint, GLfloat, GLfloat, GLfloat))                                                             \
    X(void, glGenSamplers, (GLsizei, GLuint *))                                                                              X(void, glBindSampler, (GLuint, GLuint))                                                                                 X(void, glSamplerParameteri, (GLuint, GLenum, GLint))                                                                    X(void, glGenQueries, (GLsizei, GLuint *))                                                                               X(void, glBeginQuery, (GLenum, GLuint))                                                                                  X(void, glEndQuery, (GLenum))                                                                                            X(void, glGetQueryObjectiv, (GLuint, GLenum, GLint *))                                                                   X(void, glGetQueryObjectui64v, (GLuint, GLenum, uint64_t *))                                                             X(void, glFlush, (void))

#define PS2GL_DECLARE(ret, name, args) using PFN_##name = ret(PS2GL_APIENTRY *) args; PFN_##name name = nullptr;
    PS2GL_FUNCS(PS2GL_DECLARE)
#undef PS2GL_DECLARE

#if defined(_WIN32)
    void *glProc(const char *name)
    {
        void *p = reinterpret_cast<void *>(wglGetProcAddress(name));
        const auto bad = reinterpret_cast<std::intptr_t>(p);
        if (bad == 0 || bad == 1 || bad == 2 || bad == 3 || bad == -1)
        {
            static HMODULE s_gl = LoadLibraryA("opengl32.dll");
            p = s_gl ? reinterpret_cast<void *>(GetProcAddress(s_gl, name)) : nullptr;
        }
        return p;
    }

    // Imagem na resolucao interna direto para a janela: a thread principal cria (ps2GpuPresentInitHost) um contexto que
    // divide os objetos com o do raylib e a thread da GS o usa. A GS desenha o quadro numa de 3 texturas e publica; a
    // janela pega a ultima (glWaitSync na cerca de pronto) e devolve com outra cerca depois de desenhar.
    using CreateAttribsFn = HGLRC(WINAPI *)(HDC, HGLRC, const int *);
    struct GpuPresentShared
    {
        std::mutex m;
        HGLRC rc = nullptr; // criado pela thread principal, para a thread da GS
        int pf = 0;
        PIXELFORMATDESCRIPTOR pfd{};
        bool shared = false; // a thread da GS esta num contexto que divide os objetos com a janela
        struct Slot
        {
            GLuint tex = 0;
            int w = 0, h = 0;
            GLsync ready = nullptr; // GS -> janela: o quadro terminou
            GLsync done = nullptr;  // janela -> GS: terminou de desenhar com a textura
        } slots[3];
        int published = -1; // ultimo quadro pronto (-1: a janela usa a imagem da CPU)
        int held = -1;      // o que a janela esta desenhando
    };
    GpuPresentShared &gpuShared()
    {
        static GpuPresentShared s;
        return s;
    }

    // Contexto OpenGL 3.3 core numa janela invisivel, criado na thread que vai usa-lo.
    struct GlContext
    {
        HWND hwnd = nullptr;
        HDC dc = nullptr;
        HGLRC rc = nullptr;
        bool shared = false;

        bool makeWindow()
        {
            HINSTANCE inst = GetModuleHandleW(nullptr);
            WNDCLASSW wc{};
            wc.style = CS_OWNDC;
            wc.lpfnWndProc = DefWindowProcW;
            wc.hInstance = inst;
            wc.lpszClassName = L"PS2RecompGsGl";
            RegisterClassW(&wc); // ja registrada numa segunda criacao: tudo bem
            hwnd = CreateWindowExW(0, L"PS2RecompGsGl", L"", WS_POPUP, 0, 0, 16, 16, nullptr, nullptr, inst, nullptr);
            if (!hwnd)
                return false;
            dc = GetDC(hwnd);
            return dc != nullptr;
        }

        void dropWindow()
        {
            if (hwnd)
            {
                if (dc)
                    ReleaseDC(hwnd, dc);
                DestroyWindow(hwnd);
            }
            hwnd = nullptr;
            dc = nullptr;
        }

        bool create()
        {
            HGLRC shareRc = nullptr;
            int sharePf = 0;
            PIXELFORMATDESCRIPTOR sharePfd{};
            {
                GpuPresentShared &g = gpuShared();
                std::lock_guard<std::mutex> lock(g.m);
                shareRc = g.rc;
                sharePf = g.pf;
                sharePfd = g.pfd;
                g.rc = nullptr;
            }
            if (shareRc)
            {
                // o contexto da thread principal: a janela invisivel precisa do mesmo formato de pixel da janela do jogo
                if (makeWindow() && SetPixelFormat(dc, sharePf, &sharePfd) && wglMakeCurrent(dc, shareRc))
                {
                    rc = shareRc;
                    shared = true;
                    return true;
                }
                std::fprintf(stderr, "[GS gl] contexto compartilhado com a janela nao serviu (erro %lu): a resolucao interna fica na nativa\n",
                             GetLastError());
                wglDeleteContext(shareRc);
                dropWindow();
            }
            else
                std::fprintf(stderr, "[GS gl] sem contexto dividido com a janela (criado antes dela?): resolucao interna so a nativa\n");
            if (!makeWindow())
                return false;
            PIXELFORMATDESCRIPTOR pfd{};
            pfd.nSize = sizeof(pfd);
            pfd.nVersion = 1;
            pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
            pfd.iPixelType = PFD_TYPE_RGBA;
            pfd.cColorBits = 32;
            pfd.cDepthBits = 24;
            pfd.iLayerType = PFD_MAIN_PLANE;
            const int pf = ChoosePixelFormat(dc, &pfd);
            if (pf == 0 || !SetPixelFormat(dc, pf, &pfd))
                return false;
            HGLRC tmp = wglCreateContext(dc);
            if (!tmp || !wglMakeCurrent(dc, tmp))
                return false;
            auto createAttribs = reinterpret_cast<CreateAttribsFn>(wglGetProcAddress("wglCreateContextAttribsARB"));
            if (createAttribs)
            {
                const int attribs[] = {0x2091 /*MAJOR*/, 3, 0x2092 /*MINOR*/, 3, 0x9126 /*PROFILE_MASK*/, 1 /*CORE*/, 0};
                rc = createAttribs(dc, nullptr, attribs);
            }
            wglMakeCurrent(nullptr, nullptr);
            wglDeleteContext(tmp);
            return rc && wglMakeCurrent(dc, rc);
        }

        ~GlContext()
        {
            if (rc)
            {
                wglMakeCurrent(nullptr, nullptr);
                wglDeleteContext(rc);
            }
            dropWindow();
        }
    };
#else
    void *glProc(const char *) { return nullptr; }
    struct GlContext
    {
        bool shared = false;
        bool create() { return false; }
    };
#endif

    bool loadGl()
    {
        bool ok = true;
#define PS2GL_LOAD(ret, name, args)                                       \
    name = reinterpret_cast<PFN_##name>(glProc(#name));                  \
    if (!name)                                                            \
    {                                                                     \
        std::fprintf(stderr, "[GS gl] funcao OpenGL ausente: %s\n", #name); \
        ok = false;                                                       \
    }
        PS2GL_FUNCS(PS2GL_LOAD)
#undef PS2GL_LOAD
        return ok;
    }

    // ---------------------------------------------------------------- shaders
    const char *kVertexShader = R"(#version 330 core
layout(location = 0) in vec3 a_pos;   // x, y em pixels do alvo (ja sem o XYOFFSET), z ja normalizado
layout(location = 1) in vec4 a_col;   // 0..255
layout(location = 2) in vec3 a_tex;   // texel (u, v, 1) ou (s, t, q)
layout(location = 3) in float a_fog;  // 0..255
uniform vec2 u_targetSize;
uniform float u_pixOff;  // 0.5 / escala
noperspective out vec4 v_col;
flat out vec4 v_colFlat;
noperspective out vec3 v_tex;
noperspective out float v_fog;
noperspective out float v_z;
void main()
{
    // A GS amostra no pixel inteiro; o OpenGL no centro (+0.5). Na resolucao interna S vezes maior o pixel x da GS vira
    // os S x S pixels [x*S, x*S + S): o primeiro amostra em x (como na nativa), os outros em x + k/S.
    vec2 p = (a_pos.xy + vec2(u_pixOff)) / u_targetSize * 2.0 - 1.0;
    gl_Position = vec4(p, 0.0, 1.0);
    v_col = a_col;
    v_colFlat = a_col;
    v_tex = a_tex;
    v_fog = a_fog;
    v_z = a_pos.z;
}
)";

    // Mesmas contas do GSCpuBackend (combineTexture, alpha test, fog, mistura), em 0..255.
    const char *kFragmentShader = R"(#version 330 core
noperspective in vec4 v_col;
flat in vec4 v_colFlat;
noperspective in vec3 v_tex;
noperspective in float v_fog;
noperspective in float v_z;
layout(location = 0, index = 0) out vec4 o_col;
layout(location = 0, index = 1) out vec4 o_fac;
uniform sampler2D u_tex;
uniform int u_tme;
uniform int u_iip;
uniform int u_coordMode;   // 0 = texel direto, 1 = s/q, t/q
uniform int u_linear;
uniform int u_hwFilter;    // 1: o desenho tem um sampler bilinear com a borda do CLAMP (ver sampleTex)
uniform int u_tfx;
uniform int u_tcc;
uniform ivec2 u_texSize;
uniform ivec2 u_texOrigin; // alvo usado como textura: linha/coluna de inicio
uniform ivec2 u_wrap;
uniform ivec4 u_region;    // minU, maxU, minV, maxV
uniform int u_texaMode;    // 0 = textura ja em RGBA, 1 = CT24 (TEXA), 2 = CT16 (TEXA)
uniform int u_texDepth;    // 1: u_tex e um alvo de Z (z / 2^24) lido como textura Z24
uniform ivec3 u_texa;      // ta0, ta1, aem
uniform int u_texScale;    // alvo lido como textura na resolucao interna: S x S texels por texel da GS (1 = nativa)
uniform int u_ate;
uniform int u_atst;
uniform int u_aref;
uniform int u_afailPass;   // 0 = desenha quem passa no alpha test, 1 = quem falha (AFAIL)
uniform int u_fge;
uniform vec3 u_fogCol;
uniform int u_fba;
uniform int u_shaderBlend; // 0 = cor crua, 1 = Cs*X, 2 = Cs*(1+X), 3 = Cs*(1-X), 4 = zero
uniform int u_blendFix;    // 1: X = FIX, 0: X = As
uniform float u_fix;
uniform int u_pabe;
uniform int u_fb16;
uniform sampler2D u_dst;   // copia do alvo (mesmas coordenadas) quando u_dstRead
uniform int u_dstRead;     // 1: mistura feita aqui com Cd/Ad lidos da copia (GL_DST_ALPHA seria Ad/255, nao Ad/128)
uniform int u_blendSel;    // ALPHA: A | B << 2 | C << 4 | D << 6
uniform float u_pixOff;    // 0.5 / escala (a escala S = 0.5 / u_pixOff)
uniform int u_texNative;   // alvo lido com conteudo nativo (reducao do bloom): amostra nos texels da GS, 1 texel por bloco S x S
uniform int u_dstNative;   // desenho num alvo nativo: cada bloco S x S sai igual ao pixel da GS (avaliado no 1o subpixel)
vec3 g_tex;                // v_tex (ou v_tex no 1o subpixel do bloco, com u_dstNative)

int wrapc(int c, int size, int mode, int mn, int mx)
{
    if (mode == 0) return c & (size - 1);
    if (mode == 1) return clamp(c, 0, size - 1);
    if (mode == 2) return clamp(c, mn, mx);
    return (c & mn) | mx;
}

vec4 fetchTex(ivec2 p)
{
    vec4 t;
    if (u_texDepth != 0)
    {
        // os 3 bytes do Z, arredondado como na descida (download) do alvo de Z
        float s = texelFetch(u_tex, p, 0).r * 16777216.0;
        float fl = floor(s);
        uint zi = uint(min(s - fl >= 0.5 ? fl + 1.0 : fl, 16777215.0));
        t = vec4(float(zi & 255u), float((zi >> 8) & 255u), float((zi >> 16) & 255u), 0.0);
    }
    else
        t = floor(texelFetch(u_tex, p, 0) * 255.0 + 0.5);
    bool black = (t.r + t.g + t.b) == 0.0;
    if (u_texaMode == 1)
        t.a = (u_texa.z != 0 && black) ? 0.0 : float(u_texa.x);
    else if (u_texaMode == 2)
        t.a = (t.a >= 128.0) ? float(u_texa.y) : ((u_texa.z != 0 && black) ? 0.0 : float(u_texa.x));
    return t;
}

vec4 texel(int u, int v)
{
    u = wrapc(u, u_texSize.x, u_wrap.x, u_region.x, u_region.y);
    v = wrapc(v, u_texSize.y, u_wrap.y, u_region.z, u_region.w);
    ivec2 p = ivec2(u, v) + u_texOrigin;
    return fetchTex(u_texNative != 0 ? p * u_texScale : p);
}

// Texel (hu, hv) de um alvo na resolucao interna: o texel da GS que o contem passa pelo CLAMP/REPEAT e o deslocamento
// dentro dele fica.
vec4 texelHi(int hu, int hv)
{
    int s = u_texScale;
    int u = hu >= 0 ? hu / s : -((s - 1 - hu) / s);
    int v = hv >= 0 ? hv / s : -((s - 1 - hv) / s);
    ivec2 sub = ivec2(hu - u * s, hv - v * s);
    u = wrapc(u, u_texSize.x, u_wrap.x, u_region.x, u_region.y);
    v = wrapc(v, u_texSize.y, u_wrap.y, u_region.z, u_region.w);
    return fetchTex((ivec2(u, v) + u_texOrigin) * s + sub);
}

// Texel (u, v) da GS de um alvo na resolucao interna como a media dos S x S texels dele (ate 3 x 3 amostras).
vec4 texelAvg(int u, int v)
{
    int n = u_texScale;
    u = wrapc(u, u_texSize.x, u_wrap.x, u_region.x, u_region.y);
    v = wrapc(v, u_texSize.y, u_wrap.y, u_region.z, u_region.w);
    ivec2 base = (ivec2(u, v) + u_texOrigin) * n;
    int k = min(n, 3);
    vec4 acc = vec4(0.0);
    for (int j = 0; j < k; ++j)
        for (int i = 0; i < k; ++i)
            acc += fetchTex(base + ivec2((i * n + n / 2) / k, (j * n + n / 2) / k));
    return floor(acc / float(k * k) + 0.5);
}

vec4 sampleTex()
{
    float uf;
    float vf;
    if (u_coordMode == 0)
    {
        uf = g_tex.x;
        vf = g_tex.y;
    }
    else
    {
        float q = abs(g_tex.z) > 1e-8 ? g_tex.z : 1.0;
        uf = g_tex.x / q * float(u_texSize.x);
        vf = g_tex.y / q * float(u_texSize.y);
    }
    if (u_texScale > 1 && u_texNative == 0)
    {
        // alvo na resolucao interna: amostra a textura grande (nas coordenadas da GS vezes S)
        float s = float(u_texScale);
        if (u_dstNative != 0)
        {
            // reducao para um alvo nativo (bloom): conta da GS nos texels nativos, cada um a media do seu bloco S x S
            // (no PS2 o bilinear da reducao 2:1 mistura 2 texels; amostrar a alta num ponto so deixava degraus)
            if (u_linear == 0)
                return texelAvg(int(floor(uf + 1.0 / 1024.0)), int(floor(vf + 1.0 / 1024.0)));
            if (u_hwFilter != 0 && u_texaMode == 0 && u_texDepth == 0 && u_wrap.x == 1 && u_wrap.y == 1)
            {
                // reducao do bloom: bilinear das medias dos blocos S x S ~ media de 4 amostras filtradas pela placa em
                // volta do ponto (16 leituras de antes viravam 36); corte no retangulo do alvo como no CLAMP
                vec2 lo = vec2(u_texOrigin) * s + 0.5;
                vec2 hi = vec2(u_texOrigin + u_texSize) * s - 0.5;
                vec2 c0 = vec2(uf, vf) * s + vec2(u_texOrigin) * s;
                vec2 ts = vec2(textureSize(u_tex, 0));
                float q = s * 0.5;
                vec4 acc = texture(u_tex, clamp(c0 + vec2(-q, -q), lo, hi) / ts) + texture(u_tex, clamp(c0 + vec2(q, -q), lo, hi) / ts) +
                           texture(u_tex, clamp(c0 + vec2(-q, q), lo, hi) / ts) + texture(u_tex, clamp(c0 + vec2(q, q), lo, hi) / ts);
                return floor(acc * (255.0 / 4.0) + 0.5);
            }
            float su = uf - 0.5;
            float sv = vf - 0.5;
            int u0 = int(floor(su));
            int v0 = int(floor(sv));
            float wx = float(clamp(int((su - float(u0)) * 256.0 + 0.5), 0, 256));
            float wy = float(clamp(int((sv - float(v0)) * 256.0 + 0.5), 0, 256));
            vec4 top = texelAvg(u0, v0) * (256.0 - wx) + texelAvg(u0 + 1, v0) * wx;
            vec4 bot = texelAvg(u0, v0 + 1) * (256.0 - wx) + texelAvg(u0 + 1, v0 + 1) * wx;
            return floor((top * (256.0 - wy) + bot * wy) / 65536.0);
        }
        if (u_linear == 0)
            return texelHi(int(floor(uf * s + s / 1024.0)), int(floor(vf * s + s / 1024.0)));
        if (u_hwFilter != 0 && u_texaMode == 0 && u_texDepth == 0 && u_wrap.x == 1 && u_wrap.y == 1)
        {
            // alvo na resolucao interna com CLAMP: o CLAMP vira um corte da posicao no retangulo do alvo (meio texel
            // para dentro), e a placa filtra
            vec2 lo = vec2(u_texOrigin) * s + 0.5;
            vec2 hi = vec2(u_texOrigin + u_texSize) * s - 0.5;
            vec2 hp = clamp(vec2(uf, vf) * s + vec2(u_texOrigin) * s, lo, hi);
            return floor(texture(u_tex, hp / vec2(textureSize(u_tex, 0))) * 255.0 + 0.5);
        }
        float hu = uf * s - 0.5;
        float hv = vf * s - 0.5;
        int h0 = int(floor(hu));
        int k0 = int(floor(hv));
        float hx = float(clamp(int((hu - float(h0)) * 256.0 + 0.5), 0, 256));
        float hy = float(clamp(int((hv - float(k0)) * 256.0 + 0.5), 0, 256));
        vec4 htop = texelHi(h0, k0) * (256.0 - hx) + texelHi(h0 + 1, k0) * hx;
        vec4 hbot = texelHi(h0, k0 + 1) * (256.0 - hx) + texelHi(h0 + 1, k0 + 1) * hx;
        return floor((htop * (256.0 - hy) + hbot * hy) / 65536.0);
    }
    // Filtro da placa (PS2_GL_HWFILTER, padrao): textura comum com REPEAT/CLAMP, sem TEXA nem regiao. Os pesos sao de 8
    // bits como os da GS (a placa tambem); a diferenca e o arredondamento de +-1. O sampler do desenho tem a borda certa.
    if (u_linear != 0 && u_hwFilter != 0 && u_texaMode == 0 && u_texDepth == 0 && u_texNative == 0 && u_wrap.x <= 1 &&
        u_wrap.y <= 1 && u_texOrigin == ivec2(0) && textureSize(u_tex, 0) == u_texSize)
        return floor(texture(u_tex, vec2(uf, vf) / vec2(u_texSize)) * 255.0 + 0.5);
    // Sem filtro a GS pega o texel floor(u). A interpolacao da GPU pode entregar n - 0.00001 num sprite 1:1 com u = n
    // exato (agora o u e avaliado no pixel inteiro), entao vai uma folga de 1/1024 de texel.
    if (u_linear == 0)
        return texel(int(floor(uf + 1.0 / 1024.0)), int(floor(vf + 1.0 / 1024.0)));
    float su = uf - 0.5;
    float sv = vf - 0.5;
    int u0 = int(floor(su));
    int v0 = int(floor(sv));
    float wx = float(clamp(int((su - float(u0)) * 256.0 + 0.5), 0, 256));
    float wy = float(clamp(int((sv - float(v0)) * 256.0 + 0.5), 0, 256));
    vec4 top = texel(u0, v0) * (256.0 - wx) + texel(u0 + 1, v0) * wx;
    vec4 bot = texel(u0, v0 + 1) * (256.0 - wx) + texel(u0 + 1, v0 + 1) * wx;
    return floor((top * (256.0 - wy) + bot * wy) / 65536.0);
}

bool alphaPass(float a)
{
    int ai = int(a);
    if (u_atst == 0) return false;
    if (u_atst == 1) return true;
    if (u_atst == 2) return ai < u_aref;
    if (u_atst == 3) return ai <= u_aref;
    if (u_atst == 4) return ai == u_aref;
    if (u_atst == 5) return ai >= u_aref;
    if (u_atst == 6) return ai > u_aref;
    return ai != u_aref;
}

void main()
{
    // As derivadas ficam fora de qualquer if. Interpolacao afim (noperspective): o valor no 1o subpixel do bloco e
    // v + dF/dx * dx + dF/dy * dy.
    float sc = 0.5 / u_pixOff;
    vec2 nOff = floor(gl_FragCoord.xy / sc) * sc + vec2(0.5) - gl_FragCoord.xy;
    vec3 dTx = dFdx(v_tex), dTy = dFdy(v_tex);
    vec4 dCx = dFdx(v_col), dCy = dFdy(v_col);
    float dFx = dFdx(v_fog), dFy = dFdy(v_fog);
    g_tex = v_tex;
    vec4 colI = v_col;
    float fogI = v_fog;
    if (u_dstNative != 0)
    {
        g_tex = v_tex + dTx * nOff.x + dTy * nOff.y;
        colI = clamp(v_col + dCx * nOff.x + dCy * nOff.y, vec4(0.0), vec4(255.0));
        fogI = clamp(v_fog + dFx * nOff.x + dFy * nOff.y, 0.0, 255.0);
    }
    vec4 vc = floor(u_iip != 0 ? colI : v_colFlat);
    vec4 c = vc;
    if (u_tme != 0)
    {
        vec4 t = sampleTex();
        if (u_tfx == 0)
        {
            c.rgb = min(floor(t.rgb * vc.rgb / 128.0), vec3(255.0));
            c.a = u_tcc != 0 ? min(floor(t.a * vc.a / 128.0), 255.0) : vc.a;
        }
        else if (u_tfx == 1)
        {
            c.rgb = t.rgb;
            c.a = u_tcc != 0 ? t.a : vc.a;
        }
        else if (u_tfx == 2)
        {
            c.rgb = min(floor(t.rgb * vc.rgb / 128.0) + vc.a, vec3(255.0));
            c.a = u_tcc != 0 ? min(t.a + vc.a, 255.0) : vc.a;
        }
        else
        {
            c.rgb = min(floor(t.rgb * vc.rgb / 128.0) + vc.a, vec3(255.0));
            c.a = u_tcc != 0 ? t.a : vc.a;
        }
    }
    if (u_fge != 0)
    {
        float f = floor(fogI);
        c.rgb = floor(f * c.rgb / 256.0) + floor((255.0 - f) * u_fogCol / 256.0);
    }
    if (u_ate != 0)
    {
        bool p = alphaPass(c.a);
        if ((u_afailPass == 0) != p)
            discard;
    }
    float as = c.a;
    float x = u_blendFix != 0 ? u_fix : as;
    if (u_pabe != 0 && as < 128.0)
        x = 128.0; // (Cs - Cd) * 1 + Cd = Cs no modo comum
    vec3 rgb = c.rgb;
    if (u_shaderBlend == 1)
        rgb = floor(rgb * x / 128.0);
    else if (u_shaderBlend == 2)
        rgb = min(floor(rgb * x / 128.0) + rgb, vec3(255.0));
    else if (u_shaderBlend == 3)
        rgb = max(rgb + floor(-rgb * x / 128.0), vec3(0.0));
    else if (u_shaderBlend == 4)
        rgb = vec3(0.0);
    if (u_dstRead != 0)
    {
        vec4 d = texelFetch(u_dst, ivec2(gl_FragCoord.xy), 0);
        vec3 cd = floor(d.rgb * 255.0 + 0.5);
        float ad = floor(d.a * 255.0 + 0.5);
        int sa = u_blendSel & 3, sb = (u_blendSel >> 2) & 3, sc = (u_blendSel >> 4) & 3, sd = (u_blendSel >> 6) & 3;
        vec3 ca = sa == 0 ? c.rgb : (sa == 1 ? cd : vec3(0.0));
        vec3 cb = sb == 0 ? c.rgb : (sb == 1 ? cd : vec3(0.0));
        vec3 cdd = sd == 0 ? c.rgb : (sd == 1 ? cd : vec3(0.0));
        float xc = sc == 0 ? as : (sc == 1 ? ad : u_fix);
        if (u_pabe != 0 && as < 128.0)
            rgb = c.rgb;
        else
            rgb = clamp(floor((ca - cb) * xc / 128.0) + cdd, vec3(0.0), vec3(255.0));
    }
    float aout = u_fba != 0 ? float(int(as) | 128) : as;
    if (u_fb16 != 0)
    {
        vec3 q = floor(rgb / 8.0);
        rgb = q * 8.0 + floor(q / 4.0);
        aout = aout >= 128.0 ? 128.0 : 0.0;
    }
    o_col = vec4(rgb / 255.0, aout / 255.0);
    o_fac = vec4(clamp(x / 128.0, 0.0, 1.0));
    gl_FragDepth = v_z;
}
)";

    // Copia entre vistas da mesma memoria pela GPU: outro FBW ou outra ordem de blocos (C32 <-> Z32), cor -> Z24 e
    // Z24 -> cor. Cada pixel do destino acha o seu bloco na memoria e o pixel da origem que mora la. Um triangulo cobre o
    // alvo; o scissor limita as linhas.
    const char *kViewVertexShader = R"(#version 330 core
void main()
{
    gl_Position = vec4(float((gl_VertexID & 1) * 4 - 1), float((gl_VertexID >> 1) * 4 - 1), 0.0, 1.0);
}
)";

    const char *kViewFragmentShader = R"(#version 330 core
uniform sampler2D u_src;
uniform ivec4 u_dstG;    // bloco base, paginas por linha, ordem dos blocos (0 = C32, 1 = Z32), modo (0 cor, 1 cor -> Z24, 2 Z24 -> cor)
uniform ivec3 u_srcG;    // bloco base, paginas por linha, ordem dos blocos
uniform ivec2 u_srcRows; // linhas [y0, y1) da origem que valem: o resto do destino fica como esta
uniform int u_scale;     // resolucao interna: S x S texels por pixel da GS nos dois alvos
layout(location = 0) out vec4 o_col;
const int kC32[32] = int[32](0, 1, 4, 5, 16, 17, 20, 21, 2, 3, 6, 7, 18, 19, 22, 23, 8, 9, 12, 13, 24, 25, 28, 29, 10, 11, 14, 15, 26, 27, 30, 31);
const int kZ32[32] = int[32](24, 25, 28, 29, 8, 9, 12, 13, 26, 27, 30, 31, 10, 11, 14, 15, 16, 17, 20, 21, 0, 1, 4, 5, 18, 19, 22, 23, 2, 3, 6, 7);
const int kC32Pos[32] = int[32](0, 1, 8, 9, 2, 3, 10, 11, 16, 17, 24, 25, 18, 19, 26, 27, 4, 5, 12, 13, 6, 7, 14, 15, 20, 21, 28, 29, 22, 23, 30, 31);
const int kZ32Pos[32] = int[32](20, 21, 28, 29, 22, 23, 30, 31, 4, 5, 12, 13, 6, 7, 14, 15, 16, 17, 24, 25, 18, 19, 26, 27, 0, 1, 8, 9, 2, 3, 10, 11);
void main()
{
    ivec2 hp = ivec2(gl_FragCoord.xy);
    ivec2 p = hp / u_scale;
    ivec2 sub = hp - p * u_scale;
    int pos = ((p.y & 31) >> 3) * 8 + ((p.x & 63) >> 3);
    int blk = u_dstG.z == 0 ? kC32[pos] : kZ32[pos];
    int rel = (u_dstG.x + ((p.y >> 5) * u_dstG.y + (p.x >> 6)) * 32 + blk - u_srcG.x) & 16383;
    int sp = rel >> 5;
    int spos = u_srcG.z == 0 ? kC32Pos[rel & 31] : kZ32Pos[rel & 31];
    ivec2 s = ivec2((sp % u_srcG.y) * 64 + (spos & 7) * 8 + (p.x & 7), (sp / u_srcG.y) * 32 + (spos >> 3) * 8 + (p.y & 7));
    if (s.y < u_srcRows.x || s.y >= u_srcRows.y || s.x >= 1024)
        discard;
    vec4 c = texelFetch(u_src, s * u_scale + sub, 0);
    if (u_dstG.w == 2)
    {
        float zs = c.r * 16777216.0;
        float fl = floor(zs);
        uint zi = uint(min(zs - fl >= 0.5 ? fl + 1.0 : fl, 16777215.0));
        c = vec4(float(zi & 255u), float((zi >> 8) & 255u), float((zi >> 16) & 255u), 0.0) / 255.0;
    }
    vec3 b = floor(c.rgb * 255.0 + 0.5);
    gl_FragDepth = u_dstG.w == 1 ? (b.r + b.g * 256.0 + b.b * 65536.0) / 16777216.0 : 0.0;
    o_col = c;
}
)";

    // Blocos que uma transferencia reescreveu num alvo, da VRAM para a textura dele num desenho so: u_src tem o retangulo
    // da VRAM ja convertido (cor RGBA8 ou Z em float) e u_mask um texel por 8 colunas x 1 linha dele (1 = sobe). Antes
    // era uma leitura da VRAM e um glTexSubImage2D por bloco de 8x8: a textura nova de um item no RPG do UN5 (blocos
    // espalhados pelo swizzle) virava centenas de milhares de chamadas.
    const char *kScatterFragmentShader = R"(#version 330 core
uniform sampler2D u_src;
uniform sampler2D u_mask;
uniform ivec2 u_org;
uniform int u_depth;
uniform int u_scale;   // resolucao interna do alvo: cada texel de u_src cobre S x S
uniform int u_noMask;  // 1: o retangulo todo sobe (uploadRect na resolucao interna)
layout(location = 0) out vec4 o_col;
void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy) / u_scale - u_org;
    if (u_noMask == 0 && texelFetch(u_mask, ivec2(p.x >> 3, p.y), 0).r < 0.5)
        discard;
    vec4 c = texelFetch(u_src, p, 0);
    gl_FragDepth = u_depth != 0 ? c.r : 0.0;
    o_col = c;
}
)";

    // Alvo na resolucao interna -> pixels da GS (descida para a VRAM): o primeiro dos S x S de cada pixel, o que amostra
    // na mesma posicao da nativa. De um alvo de Z sai o Z em .r (textura R32F).
    const char *kDownFragmentShader = R"(#version 330 core
uniform sampler2D u_src;
uniform ivec2 u_org;
uniform int u_scale;
layout(location = 0) out vec4 o_col;
void main()
{
    o_col = texelFetch(u_src, (ivec2(gl_FragCoord.xy) + u_org) * u_scale, 0);
}
)";

    // Imagem para a janela direto da GPU: o retangulo do buffer de exibicao (texels da textura grande), alfa 1.
    const char *kPresentFragmentShader = R"(#version 330 core
uniform sampler2D u_src;
uniform ivec2 u_org;
layout(location = 0) out vec4 o_col;
void main()
{
    o_col = vec4(texelFetch(u_src, ivec2(gl_FragCoord.xy) + u_org, 0).rgb, 1.0);
}
)";

    GLuint compileShader(GLenum type, const char *src)
    {
        const GLuint s = glCreateShader(type);
        ps2OsdGs().shaderCompiles.fetch_add(1u, std::memory_order_relaxed); // aviso no OSD
        glShaderSource(s, 1, &src, nullptr);
        glCompileShader(s);
        GLint ok = 0;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok)
        {
            char log[4096] = {};
            glGetShaderInfoLog(s, sizeof(log) - 1, nullptr, log);
            std::fprintf(stderr, "[GS gl] erro no shader:\n%s\n", log);
            glDeleteShader(s);
            return 0;
        }
        return s;
    }

    // ---------------------------------------------------------------- memoria da GS
    constexpr uint32_t kPages = 512;          // 4 MB / 8 KB
    constexpr int kTargetW = 1024;
    constexpr int kTargetH = 1024;

    struct PsmGeom
    {
        uint32_t pw, ph;
    };

    PsmGeom psmGeom(uint32_t psm)
    {
        switch (psm)
        {
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            return {64, 64};
        case GS_PSM_T8:
            return {128, 64};
        case GS_PSM_T4:
            return {128, 128};
        default:
            return {64, 32};
        }
    }

    bool is16(uint32_t psm) { return (psm & 0x7u) == 2u; }
    bool isZ(uint32_t psm) { return (psm & 0x30u) == 0x30u; }

    // Ordem dos blocos de 256 bytes na pagina (linha de blocos * colunas + coluna -> bloco), como em ps2_gs_memory.cpp.
    constexpr uint8_t kBlkC32[32] = {0, 1, 4, 5, 16, 17, 20, 21, 2, 3, 6, 7, 18, 19, 22, 23, 8, 9, 12, 13, 24, 25, 28, 29, 10, 11, 14, 15, 26, 27, 30, 31};
    constexpr uint8_t kBlkZ32[32] = {24, 25, 28, 29, 8, 9, 12, 13, 26, 27, 30, 31, 10, 11, 14, 15, 16, 17, 20, 21, 0, 1, 4, 5, 18, 19, 22, 23, 2, 3, 6, 7};
    constexpr uint8_t kBlkC16[32] = {0, 2, 8, 10, 1, 3, 9, 11, 4, 6, 12, 14, 5, 7, 13, 15, 16, 18, 24, 26, 17, 19, 25, 27, 20, 22, 28, 30, 21, 23, 29, 31};
    constexpr uint8_t kBlkC16S[32] = {0, 2, 16, 18, 1, 3, 17, 19, 8, 10, 24, 26, 9, 11, 25, 27, 4, 6, 20, 22, 5, 7, 21, 23, 12, 14, 28, 30, 13, 15, 29, 31};
    constexpr uint8_t kBlkZ16[32] = {24, 26, 16, 18, 25, 27, 17, 19, 28, 30, 20, 22, 29, 31, 21, 23, 8, 10, 0, 2, 9, 11, 1, 3, 12, 14, 4, 6, 13, 15, 5, 7};
    constexpr uint8_t kBlkZ16S[32] = {24, 26, 8, 10, 25, 27, 9, 11, 16, 18, 0, 2, 17, 19, 1, 3, 28, 30, 12, 14, 29, 31, 13, 15, 20, 22, 4, 6, 21, 23, 5, 7};
    constexpr uint8_t kBlkP8[32] = {0, 1, 4, 5, 16, 17, 20, 21, 2, 3, 6, 7, 18, 19, 22, 23, 8, 9, 12, 13, 24, 25, 28, 29, 10, 11, 14, 15, 26, 27, 30, 31};
    constexpr uint8_t kBlkP4[32] = {0, 2, 8, 10, 1, 3, 9, 11, 4, 6, 12, 14, 5, 7, 13, 15, 16, 18, 24, 26, 17, 19, 25, 27, 20, 22, 28, 30, 21, 23, 29, 31};
    // o inverso nos alvos de 32 bits: bloco -> linha de blocos * 8 + coluna
    constexpr uint8_t kPosC32[32] = {0, 1, 8, 9, 2, 3, 10, 11, 16, 17, 24, 25, 18, 19, 26, 27, 4, 5, 12, 13, 6, 7, 14, 15, 20, 21, 28, 29, 22, 23, 30, 31};
    constexpr uint8_t kPosZ32[32] = {20, 21, 28, 29, 22, 23, 30, 31, 4, 5, 12, 13, 6, 7, 14, 15, 16, 17, 24, 25, 18, 19, 26, 27, 0, 1, 8, 9, 2, 3, 10, 11};

    struct BlockGeom
    {
        uint32_t pw, ph, bw, bh, cols; // pagina e bloco em pixels, blocos por linha da pagina
        const uint8_t *table;
        bool word32; // um pixel por palavra de 32 bits: a mesma posicao dentro do bloco em C32 e Z32
    };

    // log2 de um tamanho de pagina/bloco (potencias de 2): os percursos bloco a bloco usam desvio no lugar de divisao.
    inline uint32_t log2u(uint32_t v)
    {
        unsigned long i = 0;
        _BitScanForward(&i, v);
        return i;
    }

    bool blockGeom(uint32_t psm, BlockGeom &g)
    {
        switch (psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_CT24:
        case GS_PSM_T8H:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            g = {64, 32, 8, 8, 8, kBlkC32, true};
            return true;
        case GS_PSM_Z32:
        case GS_PSM_Z24:
            g = {64, 32, 8, 8, 8, kBlkZ32, true};
            return true;
        case GS_PSM_CT16:
            g = {64, 64, 16, 8, 4, kBlkC16, false};
            return true;
        case GS_PSM_CT16S:
            g = {64, 64, 16, 8, 4, kBlkC16S, false};
            return true;
        case GS_PSM_Z16:
            g = {64, 64, 16, 8, 4, kBlkZ16, false};
            return true;
        case GS_PSM_Z16S:
            g = {64, 64, 16, 8, 4, kBlkZ16S, false};
            return true;
        case GS_PSM_T8:
            g = {128, 64, 16, 16, 8, kBlkP8, false};
            return true;
        case GS_PSM_T4:
            g = {128, 128, 32, 16, 4, kBlkP4, false};
            return true;
        default:
            return false;
        }
    }

    // Formatos de 4/8 bits que moram no byte alto da palavra de 32 bits.
    bool highByteOnly(uint32_t psm) { return psm == GS_PSM_T8H || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH; }

    // A transferencia reescreve a palavra inteira (CT24/Z24 e os formatos do byte alto guardam o resto dela).
    bool writesWholeWords(uint32_t psm)
    {
        return psm == GS_PSM_CT32 || psm == GS_PSM_CT16 || psm == GS_PSM_CT16S || psm == GS_PSM_T8 || psm == GS_PSM_T4 || psm == GS_PSM_Z32 ||
               psm == GS_PSM_Z16 || psm == GS_PSM_Z16S;
    }

    // Ordem dos blocos de um alvo de 32 bits por pixel: 0 = C32 (CT32/CT24), 1 = Z32 (Z32/Z24), -1 = outro formato.
    int layout32(uint32_t psm)
    {
        if (psm == GS_PSM_CT32 || psm == GS_PSM_CT24)
            return 0;
        if (psm == GS_PSM_Z32 || psm == GS_PSM_Z24)
            return 1;
        return -1;
    }

    struct PixRect
    {
        uint32_t x0, y0, x1, y1;
    };

    // Junta retangulos colados (mesmas linhas lado a lado, depois mesmas colunas um embaixo do outro).
    void mergeRects(std::vector<PixRect> &r)
    {
        if (r.size() < 2u)
            return;
        std::sort(r.begin(), r.end(), [](const PixRect &a, const PixRect &b)
                  { return a.y0 != b.y0 ? a.y0 < b.y0 : (a.y1 != b.y1 ? a.y1 < b.y1 : a.x0 < b.x0); });
        size_t n = 0;
        for (size_t i = 0; i < r.size(); ++i)
        {
            if (n && r[n - 1].y0 == r[i].y0 && r[n - 1].y1 == r[i].y1 && r[n - 1].x1 >= r[i].x0)
                r[n - 1].x1 = std::max(r[n - 1].x1, r[i].x1);
            else
                r[n++] = r[i];
        }
        r.resize(n);
        std::sort(r.begin(), r.end(), [](const PixRect &a, const PixRect &b)
                  { return a.x0 != b.x0 ? a.x0 < b.x0 : (a.x1 != b.x1 ? a.x1 < b.x1 : a.y0 < b.y0); });
        n = 0;
        for (size_t i = 0; i < r.size(); ++i)
        {
            if (n && r[n - 1].x0 == r[i].x0 && r[n - 1].x1 == r[i].x1 && r[n - 1].y1 >= r[i].y0)
                r[n - 1].y1 = std::max(r[n - 1].y1, r[i].y1);
            else
                r[n++] = r[i];
        }
        r.resize(n);
    }

    // Paginas [first, last) que as linhas [0, rows) e colunas [0, cols) de um buffer cobrem.
    struct PageSpan
    {
        uint32_t first = 0, last = 0;
        bool overlaps(const PageSpan &o) const { return first < o.last && o.first < last; }
    };

    PageSpan pageSpan(uint32_t basePage, uint32_t bw, uint32_t psm, uint32_t rows, uint32_t cols, bool partialFirstPage)
    {
        const PsmGeom g = psmGeom(psm);
        const uint32_t ppr = std::max<uint32_t>(1u, (std::max<uint32_t>(bw, 1u) * 64u) / g.pw);
        const uint32_t pageRows = (std::max<uint32_t>(rows, 1u) + g.ph - 1u) / g.ph;
        uint32_t last = basePage + pageRows * ppr;
        const uint32_t bufCols = std::max<uint32_t>(bw, 1u) * 64u;
        if (cols > bufCols)
            last += (cols - bufCols + g.pw - 1u) / g.pw;
        if (partialFirstPage)
            ++last;
        return {basePage, last};
    }

    PageSpan pageSpanRows(uint32_t basePage, uint32_t bw, uint32_t psm, uint32_t y0, uint32_t y1)
    {
        const PsmGeom g = psmGeom(psm);
        const uint32_t ppr = std::max<uint32_t>(1u, (std::max<uint32_t>(bw, 1u) * 64u) / g.pw);
        if (y1 <= y0)
            return {basePage, basePage};
        return {basePage + (y0 / g.ph) * ppr, basePage + ((y1 - 1u) / g.ph + 1u) * ppr};
    }

    inline uint64_t hashMix(uint64_t h, uint64_t v)
    {
        h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        return h;
    }

    uint64_t hashBytes(const uint8_t *p, size_t n, uint64_t h)
    {
        size_t i = 0;
        // 4 acumuladores independentes nos blocos grandes (as paginas de 8 KB das texturas): a cadeia
        // multiplica -> desloca de um so acumulador limitava a vazao (hashBytes ~12% da thread da GS na luta).
        if (n >= 64u)
        {
            uint64_t a = h ^ 0x9E3779B97F4A7C15ull, b = h + 0xC2B2AE3D27D4EB4Full, c = h ^ 0x165667B19E3779F9ull, d = h;
            for (; i + 32u <= n; i += 32u)
            {
                uint64_t w0, w1, w2, w3;
                std::memcpy(&w0, p + i, 8u);
                std::memcpy(&w1, p + i + 8u, 8u);
                std::memcpy(&w2, p + i + 16u, 8u);
                std::memcpy(&w3, p + i + 24u, 8u);
                a = (a ^ w0) * 0x100000001B3ull;
                b = (b ^ w1) * 0x100000001B3ull;
                c = (c ^ w2) * 0x100000001B3ull;
                d = (d ^ w3) * 0x100000001B3ull;
                a ^= a >> 29;
                b ^= b >> 29;
                c ^= c >> 29;
                d ^= d >> 29;
            }
            h = hashMix(hashMix(hashMix(hashMix(h, a), b), c), d);
        }
        for (; i + 8u <= n; i += 8u)
        {
            uint64_t w;
            std::memcpy(&w, p + i, 8u);
            h = (h ^ w) * 0x100000001B3ull;
            h ^= h >> 29;
        }
        for (; i < n; ++i)
            h = (h ^ p[i]) * 0x100000001B3ull;
        return h;
    }

    struct Vertex
    {
        float x, y, z;
        uint8_t r, g, b, a;
        float s, t, q;
        float fog;
    };
    static_assert(sizeof(Vertex) == 32, "layout do vertice");

    // Tudo que muda um draw call. Comparado com memcmp: sempre zerado antes de preencher.
    struct GlDrawState
    {
        GLuint colorTex;
        GLuint depthTex;
        GLuint tex;
        int32_t topology; // 0 triangulos, 1 linhas
        int32_t tme, coordMode, linear, tfx, tcc;
        int32_t texW, texH, texOx, texOy, wrapU, wrapV, minU, maxU, minV, maxV;
        int32_t texaMode, texDepth, ta0, ta1, aem;
        int32_t iip;
        int32_t ate, atst, aref, afail;
        int32_t fge, fogR, fogG, fogB;
        int32_t fba;
        int32_t abe, shaderBlend, blendFix, fix, pabe;
        GLenum eq, src, dst;
        int32_t zte, ztst, zwrite;
        int32_t maskR, maskG, maskB, maskA;
        int32_t fb16;
        int32_t texScale; // u_texScale: S num alvo lido como textura, 1 numa textura da VRAM
        int32_t sx0, sy0, sx1, sy1;
        int32_t texNative, dstNative; // bloom em alta: reducoes de alvo com cara de resolucao nativa
        int32_t dstRead, blendSel; // mistura com Ad: a conta inteira no shader, com o destino copiado (u_dst)
    };

    // memcmp(a, b) == 0 inline: uma vez por primitiva, e a chamada a CRT aparecia no perfil.
    inline bool sameDrawState(const GlDrawState &a, const GlDrawState &b)
    {
        const char *pa = reinterpret_cast<const char *>(&a), *pb = reinterpret_cast<const char *>(&b);
        const auto diff = [&](size_t at)
        {
            return _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i *>(pa + at)),
                                 _mm_loadu_si128(reinterpret_cast<const __m128i *>(pb + at)));
        };
        __m128i d = diff(sizeof(GlDrawState) - 16u); // o resto da divisao por 16, sobreposto
        for (size_t at = 0; at + 16u <= sizeof(GlDrawState); at += 16u)
            d = _mm_or_si128(d, diff(at));
        return _mm_movemask_epi8(_mm_cmpeq_epi8(d, _mm_setzero_si128())) == 0xFFFF;
    }

    inline void zeroDrawState(GlDrawState &s) // memset inline (mesmo motivo do sameDrawState)
    {
        char *p = reinterpret_cast<char *>(&s);
        for (size_t at = 0; at + 16u <= sizeof(GlDrawState); at += 16u)
            _mm_storeu_si128(reinterpret_cast<__m128i *>(p + at), _mm_setzero_si128());
        _mm_storeu_si128(reinterpret_cast<__m128i *>(p + sizeof(GlDrawState) - 16u), _mm_setzero_si128());
    }

    // std::floor/ceil de float sao chamadas a ucrtbase sem /arch:AVX: aqui a instrucao SSE4.1 direto.
    inline float fastFloor(float v) { return _mm_cvtss_f32(_mm_floor_ss(_mm_setzero_ps(), _mm_set_ss(v))); }
    inline float fastCeil(float v) { return _mm_cvtss_f32(_mm_ceil_ss(_mm_setzero_ps(), _mm_set_ss(v))); }

    // resize sem zerar: os buffers de upload sao sempre escritos por inteiro logo depois.
    template <class T>
    struct NoInit : std::allocator<T>
    {
        template <class U>
        struct rebind
        {
            using other = NoInit<U>;
        };
        template <class U>
        void construct(U *p)
        {
            ::new (static_cast<void *>(p)) U;
        }
        template <class U, class A, class... R>
        void construct(U *p, A &&a, R &&...r)
        {
            ::new (static_cast<void *>(p)) U(std::forward<A>(a), std::forward<R>(r)...);
        }
    };
}

// [diag] PS2_GL_WATCH: armado pelo EeScheduler (PS2_UN5_UJ_WATCH=a-b) nos quadros do UJ escolhidos.
std::atomic<bool> g_ps2GlWatchArmed{false};
// Um diagnostico precisa da imagem montada na CPU (PS2_UN5_UJ gravando um UJ): o present nao usa o caminho direto.
std::atomic<bool> g_ps2CpuFrameWanted{false};
// Filme tocando (Stubs/MPEG.cpp): a resolucao interna fica na nativa (os quadros do PSS sobem da VRAM em blocos e
// saiam com listras verticais na resolucao alta).
extern std::atomic<bool> g_ps2MovieActive;
extern std::atomic<int64_t> g_ps2MovieLastPictureMs;

// UN5, bloqueio de UJ: o print dos cacos e uma textura 256x256 (a tela reduzida e em cinza, montada pela CPU), entao
// fica serrilhado em qualquer resolucao interna. ps2GlUn5HiresRequest(1, tbp, w, h) (lado do EE, antes de uma chamada
// sincrona a GS como o download do print) pede a mesma imagem montada pela GPU do fb0 na resolucao interna (reduzida
// para w x h * S, invertida na vertical, cinza (77 R + 151 G + 28 B) / 256 como 0x37ffb0, alfa 0x80); enquanto ligada,
// desenhos com a textura CT32 w x h em tbp usam ela (como um alvo na resolucao interna). 2 = desligar.
namespace
{
    std::mutex g_un5HiresMutex;
    int g_un5HiresReq = 0;
    uint32_t g_un5HiresTbp = 0, g_un5HiresW = 0, g_un5HiresH = 0;
}
void ps2GlUn5HiresRequest(int op, uint32_t tbp, uint32_t w, uint32_t h)
{
    std::lock_guard<std::mutex> lock(g_un5HiresMutex);
    g_un5HiresReq = op;
    g_un5HiresTbp = tbp;
    g_un5HiresW = w;
    g_un5HiresH = h;
}

struct GSGLBackend::Impl
{
    GSCpuBackend &mem;
    uint8_t *vram = nullptr;
    uint32_t vramSize = 0;

    std::unique_ptr<GlContext> ctx;
    bool tried = false;
    bool ok = false;

    GLuint program = 0, vao = 0, vbo = 0;
    size_t vboBytes = 0;
    struct Uniforms
    {
        GLint targetSize, tex, tme, iip, coordMode, linear, tfx, tcc, texSize, texOrigin, wrap, region, texaMode, texDepth, texa, ate, atst,
            aref, afailPass, fge, fogCol, fba, shaderBlend, blendFix, fix, pabe, fb16, pixOff, texScale, dst, dstRead, blendSel, texNative, dstNative;
    } u{};
    bool hwFilter = false;
    GLuint linearSamplers[4] = {}; // bilinear, borda REPEAT/CLAMP em s (bit 0) e t (bit 1)
    // Resolucao interna (janela do F1): cada pixel da GS vira S x S texels nas texturas dos alvos. A VRAM, as linhas
    // sujas, as mascaras e o resto da contabilidade continuam em pixels da GS; so o que toca as texturas multiplica.
    int S = 1;
    int maxScale = 1; // GL_MAX_TEXTURE_SIZE / 1024

    struct Target
    {
        uint32_t fbp = 0, fbw = 0, psm = 0;
        bool depth = false;
        GLuint tex = 0;
        uint32_t texW = 0;         // largura da textura em pixels da GS (FBW * 64); a altura e sempre kTargetH
        uint32_t rows = 0;         // linhas desenhadas (o que volta para a VRAM)
        uint32_t uploadedRows = 0; // linhas iguais a VRAM depois da ultima subida
        bool gpuDirty = false;     // a GPU tem desenho que a VRAM nao tem
        uint32_t dirtyY0 = 0, dirtyY1 = 0; // linhas desenhadas desde a ultima descida (caixa das primitivas)
        bool stale = true;         // alvo novo: sobe inteiro da VRAM antes de usar
        uint32_t staleY0 = 0, staleY1 = 0; // linhas que a CPU reescreveu na VRAM: sobem de novo antes de usar
        uint64_t drawSeq = 0;      // ordem do ultimo desenho (entre alvos que dividem paginas, o mais novo vale)
        uint64_t aliasEpoch = ~0ull; // aliasEpoch da ultima verificacao de alvos sobrepostos
        uint32_t aliasRows = 0;
        // A CPU reescreveu blocos inteiros (transferencia) depois do desenho da GPU, sem o alvo descer: os retangulos
        // sobem da VRAM antes do proximo uso da textura (cpuRects), e no cpuMask (8 colunas por bit) a VRAM vale mesmo
        // dentro das linhas sujas, para leituras da CPU e descidas, ate a GPU desenhar por cima.
        std::vector<PixRect> cpuRects;
        std::vector<uint64_t> cpuMask;
        uint32_t maskY0 = 0, maskY1 = 0; // linhas com algum bit no cpuMask
        uint64_t xferSerial = 0;         // a transferencia em curso trata este alvo por blocos
        uint64_t cpuRectsSerial = 0;     // cpuRects ja tem os retangulos da transferencia xferSerial
        bool wroteHigh = false;          // a GPU escreveu o byte alto (alfa / Z32) desde a ultima descida
        bool nativeLook = false;         // o ultimo desenho foi uma reducao de alvo (bloom): conteudo em blocos S x S nativos
    };
    uint64_t drawCounter = 0;
    uint64_t aliasEpoch = 0; // muda quando o conjunto de linhas sujas de algum alvo cresce
    std::map<uint64_t, Target> targets; // (fbp << 1) | depth
    // Ultimo alvo de cor [0] e de Z [1] achados por target(): o desenho repete o mesmo par por milhares de primitivas e a
    // busca no map aparecia no perfil. Zerado onde um alvo sai do map (os nos do std::map nao mudam de lugar).
    uint64_t lastKey[2] = {};
    Target *lastTarget[2] = {};
    std::map<uint64_t, GLuint> fbos;    // (color << 32) | depth (cor 0: so Z)
    // copia do alvo que o desenho le e escreve ao mesmo tempo (textura do tamanho do maior alvo copiado)
    GLuint copyTex = 0;
    uint32_t copyW = 0;

    // PS2_GL_PRECISE=0 volta ao jeito antigo (sem transferencia por blocos, sem copia entre vistas na GPU, Z24 como
    // textura pela CPU), para comparar.
    const bool precise = []
    {
        const char *e = std::getenv("PS2_GL_PRECISE");
        return !(e && e[0] == '0');
    }();
    GLuint viewProgram = 0, emptyVao = 0;
    GLint uvDstG = -1, uvSrcG = -1, uvSrcRows = -1, uvScale = -1;
    GLuint scatProgram = 0, scatColor = 0, scatDepth = 0, scatMask = 0;
    GLint usOrg = -1, usDepth = -1, usScale = -1, usNoMask = -1;
    // descida na resolucao interna (kDownFragmentShader) para texturas nativas, e a imagem da janela pela GPU
    GLuint downProgram = 0, downColor = 0, downDepth = 0;
    GLint udOrg = -1, udScale = -1;
    GLuint presentProgram = 0;
    GLint upOrg = -1;
    std::vector<uint8_t> scatMaskBuf;
    std::vector<float, NoInit<float>> scatZ;
    uint64_t readGen = 1; // muda quando muda o que so a GPU tem (linhas sujas, cpuMask, alvos)
    std::unordered_map<uint64_t, uint64_t> readOk; // textura (endereco, formato, tamanho) -> readGen em que a VRAM ja servia
    uint64_t xferSerial = 0;
    uint64_t readbacks = 0; // descidas feitas (o present ve se o buffer de exibicao tinha desenho novo)
    double msRead = 0.0, msWrite = 0.0; // [diag] tempo em glReadPixels e na escrita na VRAM das descidas
    // ultima imagem do present e a chave (pedido + geracao das paginas lidas) com que saiu
    PresentationFrame lastPresent{};
    uint64_t lastPresentKey = 0;
    bool hasLastPresent = false;
    struct XferPrecise
    {
        uint64_t key;
        uint32_t fbw, psm;
        std::vector<PixRect> rects;
        std::vector<uint32_t> ready; // linha da transferencia (y) ate a qual o retangulo ja chegou inteiro; em ordem
        size_t next = 0;             // rects[next..] ainda nao chegaram
    };
    std::vector<XferPrecise> xferPrecise; // alvos sujos que a transferencia em curso reescreve por blocos
    // Reaproveitados entre transferencias (milhares por segundo): alocar rects/ready/group a cada uma aparecia no perfil.
    std::vector<XferPrecise> xferSpare;
    std::vector<PixRect> xferGroup;
    std::vector<size_t> xferOrder;
    std::vector<PixRect> footRects;
    std::vector<uint32_t> footReady;
    // Transferencia host -> VRAM em curso e quanto dela ja chegou: cada pedaco (UploadImage) invalida e manda subir so as
    // linhas novas. Antes cada pedaco invalidava a transferencia inteira e reenfileirava todos os blocos dela; com desenho
    // entre os pedacos (PATH3 intercalado), a textura de um item no primeiro arremesso no RPG do UN5 virava ~800 mil
    // subidas (~8 GB) e ~3 s de travada.
    GSTransferCommand xferCmd{};
    uint64_t xferPixels = 0;
    uint32_t xferRowsFull = 0; // linhas inteiras ja escritas, contadas do dsay
    // Texturas de alvos que sumiram (cor, Z), para o proximo alvo: criar textura e FBO a cada troca de formato (o UN5
    // troca o fbp 480 duas vezes por quadro) fazia o driver esperar.
    struct FreeTex
    {
        GLuint tex;
        uint32_t w;
    };
    std::vector<FreeTex> freeTex[2];

    std::array<uint32_t, kPages> pageGen{};
    uint64_t pageEpoch = 0; // muda com qualquer pageGen (bumpPages/reset): atalho do decodedTexture
    // Ultima textura decodificada (o mesmo desenho costuma vir em muitas primitivas seguidas): se nada mudou na VRAM
    // (pageEpoch), no que so a GPU tem (readGen) e na CLUT, e a mesma. PS2_GL_TEXLAST=0 desliga.
    struct LastTex
    {
        bool valid = false;
        uint64_t epoch = 0, readGen = 0, clutGen = 0;
        uint32_t tbp0 = 0, tbw = 0, psm = 0, w = 0, h = 0, texa = 0, clut = 0;
        uint64_t clamp = 0;
        GLuint tex = 0;
        int scale = 1;
        uint8_t alo = 0, ahi = 255;
    } lastTex;
    PageSpan transferPages{};
    bool transferActive = false;

    struct TexEntry
    {
        GLuint tex = 0;
        uint64_t lastUse = 0;
        size_t bytes = 0;
        uint64_t replJob = 0; // textura HD (gs_texreplace.cpp) carregando numa thread; 0 = nada pendente
        int scale = 1;        // texels por texel da GS (textura HD)
        uint8_t alo = 0, ahi = 255; // smallest and largest alpha of its texels
    };
    uint32_t texReplGen = 0; // ps2TexReplaceSettings().gen: ligar/desligar/reler o pacote refaz o cache
    std::unordered_map<uint64_t, TexEntry> texByContent;
    size_t texBytes = 0; // soma das texturas decodificadas: o limite de 2048 entradas sozinho deixava passar GBs
    static size_t texBudget()
    {
        // PS2_GL_TEXCACHE_MB=N: orcamento das texturas decodificadas (padrao 512 MB)
        static const size_t s_mb = [] { const char *e = std::getenv("PS2_GL_TEXCACHE_MB"); const int v = e ? std::atoi(e) : 0; return static_cast<size_t>(v > 0 ? v : 512); }();
        return s_mb << 20;
    }
    struct TexFast
    {
        uint64_t genHash = 0;
        uint64_t content = 0;
    };
    std::unordered_map<uint64_t, TexFast> texFast;
    uint64_t useSerial = 0;
    std::vector<uint32_t, NoInit<uint32_t>> scratch;

    GlDrawState cur{};
    bool hasCur = false;
    std::vector<Vertex, NoInit<Vertex>> verts; // emit() escreve todos os campos

    // [diag] PS2_GL_WATCH="x,y;x,y" (pixels do alvo PS2_GL_WATCH_FBP, padrao 0): enquanto g_ps2GlWatchArmed (o
    // EeScheduler arma nos quadros PS2_UN5_UJ_WATCH=a-b do UJ), cada lote que cobre um desses pixels le o pixel antes e
    // depois de desenhar e grava em gl_watch.txt quem mudou o que (estado GS do lote, caixa, vertices).
    struct WatchPt
    {
        int x, y;
    };
    std::vector<WatchPt> watchPts;
    uint32_t watchFbp = 0;
    bool watchParsed = false;
    float bbX0 = 1e9f, bbY0 = 1e9f, bbX1 = -1e9f, bbY1 = -1e9f; // caixa dos vertices do lote pendente
    uint32_t curFbp = ~0u;
    char curDesc[512] = {};
    uint64_t watchBatch = 0, watchPresent = 0;
    bool watchOn()
    {
        if (!watchParsed)
        {
            watchParsed = true;
            if (const char *e = std::getenv("PS2_GL_WATCH"))
                for (const char *p = e; *p;)
                {
                    int x = 0, y = 0;
                    if (std::sscanf(p, "%d,%d", &x, &y) == 2)
                        watchPts.push_back({x, y});
                    const char *sc = std::strchr(p, ';');
                    if (!sc)
                        break;
                    p = sc + 1;
                }
            if (const char *e = std::getenv("PS2_GL_WATCH_FBP"))
                watchFbp = static_cast<uint32_t>(std::atoi(e));
        }
        return !watchPts.empty() && g_ps2GlWatchArmed.load(std::memory_order_relaxed);
    }

    // O que o flushBatch deixou no OpenGL, para mandar ao driver so o que muda (antes eram ~40 chamadas e um VBO de
    // 1 MB orfao por lote; com milhares de lotes por quadro a thread do driver ficava ~87% ocupada e o present esperava
    // por ela). glDirty: codigo fora do flushBatch mexeu em ligacoes/estado (texturas, FBOs, copia entre vistas,
    // blit): o proximo lote manda tudo. Os uniforms ficam no programa principal, que so o flushBatch altera.
    struct GlCache
    {
        GLuint fbo, tex;
        GLint sx, sy, sw, sh;
        GLint blend, depth, colorMask, depthMask;
        GLenum eq, src, dst, depthFunc;
    } gc{};
    bool glDirty = true;
    GlDrawState uLast{};
    GLint uAfail = -1;
    bool uValid = false;
    size_t vboOffset = 0; // anel: o VBO so fica orfao quando da a volta
    static constexpr size_t kVboRingBytes = 16u << 20;
    // [diag] PS2_GL_STATS=1: chamadas ao driver por segundo, a cada 5 s no stderr
    struct GlStats
    {
        uint64_t batches = 0, draws = 0, verts = 0, uniforms = 0, binds = 0, orphans = 0;
        uint64_t newTex = 0, uploads = 0, uploadBytes = 0, downloads = 0, views = 0, blits = 0, xfers = 0, xferChunks = 0, scatters = 0, scatterRects = 0, settled = 0;
    } gst{};
    static bool statsOn()
    {
        static const bool s_on = [] { const char *e = std::getenv("PS2_GL_STATS"); return e && e[0] == '1'; }();
        return s_on;
    }
    // [diag] Com PS2_GL_STATS=1: tempo da GPU por tipo de trabalho (consultas GL_TIME_ELAPSED; abre uma nova a cada
    // troca de tipo e le as prontas sem esperar). O tempo ocioso da GPU dentro de uma consulta conta para o tipo aberto.
    enum GpuCat { GC_DRAW, GC_DRAWRT, GC_DSTREAD, GC_UPLOAD, GC_SCATTER, GC_XFER, GC_VIEW, GC_DOWN, GC_PRESENT, GC_N };
    int gpuCur = -1;
    GLuint gpuQ = 0;
    std::vector<GLuint> gpuFree;
    std::vector<std::pair<int, GLuint>> gpuPend;
    size_t gpuPendHead = 0;
    uint64_t gpuNs[GC_N]{};
    uint64_t gpuCnt[GC_N]{};
    double gpuPix[GC_N]{}; // area da caixa dos lotes na resolucao interna
    // area dos desenhos com bilinear por motivo de ficar no shader: 0 placa, 1 TEXA, 2 regiao, 3 alvo, 4 Z, 5 origem
    double linPix[6]{};
    // OSD (ps2_osd.cpp): uma consulta GL_TIME_ELAPSED (e as de invocacoes de shader) do primeiro trabalho da GPU depois
    // de um present ate o proximo present; o tempo ocioso entre quadros fica de fora. Desligado com PS2_GL_STATS=1
    // (as consultas por tipo de trabalho acima usam o mesmo alvo GL_TIME_ELAPSED).
    static constexpr GLenum GL_VERTEX_SHADER_INVOCATIONS = 0x82F0, GL_FRAGMENT_SHADER_INVOCATIONS = 0x82F4;
    struct OsdQ
    {
        GLuint time, vs, ps;
        bool timed, pipe;
    };
    bool osdOpen = false;
    OsdQ osdCur{};
    std::vector<OsdQ> osdPend, osdFree;
    int osdPipeOk = -1; // GL 4.6 (ARB_pipeline_statistics_query no core)
    void osdGpuOpen()
    {
        if (osdOpen || !glBeginQuery || !ps2OsdWantGpu())
            return;
        if (osdPipeOk < 0)
        {
            GLint major = 0, minor = 0;
            glGetIntegerv(0x821B /* GL_MAJOR_VERSION */, &major);
            glGetIntegerv(0x821C /* GL_MINOR_VERSION */, &minor);
            osdPipeOk = major > 4 || (major == 4 && minor >= 6) ? 1 : 0;
            // contexto 3.3 core: a extensao tem os mesmos alvos
            using GetStringiFn = const unsigned char *(WINAPI *)(GLenum, GLuint);
            if (!osdPipeOk)
                if (auto getStringi = reinterpret_cast<GetStringiFn>(wglGetProcAddress("glGetStringi")))
                {
                    GLint n = 0;
                    glGetIntegerv(0x821D /* GL_NUM_EXTENSIONS */, &n);
                    for (GLint i = 0; i < n && !osdPipeOk; ++i)
                        if (const unsigned char *e = getStringi(0x1F03 /* GL_EXTENSIONS */, static_cast<GLuint>(i)))
                            osdPipeOk = std::strcmp(reinterpret_cast<const char *>(e), "GL_ARB_pipeline_statistics_query") == 0 ? 1 : 0;
                }
            ps2OsdGs().pipeStats = osdPipeOk == 1;
        }
        if (osdFree.empty())
        {
            GLuint q[48];
            glGenQueries(48, q);
            for (int i = 0; i < 48; i += 3)
                osdFree.push_back({q[i], q[i + 1], q[i + 2], false, false});
        }
        s_osdImpl = this;
        osdCur = osdFree.back();
        osdFree.pop_back();
        osdCur.pipe = osdPipeOk == 1 && ps2OsdWantPipe();
        osdCur.timed = false; // o uso da GPU do OSD vem do Windows (ps2_osd_win.cpp); aqui so as invocacoes de shader
        if (osdCur.timed)
            glBeginQuery(GL_TIME_ELAPSED, osdCur.time);
        if (osdCur.pipe)
        {
            glBeginQuery(GL_VERTEX_SHADER_INVOCATIONS, osdCur.vs);
            glBeginQuery(GL_FRAGMENT_SHADER_INVOCATIONS, osdCur.ps);
        }
        osdOpen = true;
    }
    // fecha a consulta aberta: no present e quando a thread da GS vai esperar por trabalho (osdGsIdle), para a GPU
    // parada entre os blocos de comandos nao contar como ocupada. Varias consultas por quadro; o OSD divide a soma
    // pelos presents.
    static inline thread_local Impl *s_osdImpl = nullptr;
    static void osdGsIdle()
    {
        if (s_osdImpl)
            s_osdImpl->osdGpuEnd();
    }
    void osdGpuEnd()
    {
        if (osdOpen)
        {
            if (osdCur.timed)
                glEndQuery(GL_TIME_ELAPSED);
            if (osdCur.pipe)
            {
                glEndQuery(GL_VERTEX_SHADER_INVOCATIONS);
                glEndQuery(GL_FRAGMENT_SHADER_INVOCATIONS);
            }
            osdPend.push_back(osdCur);
            osdOpen = false;
        }
    }
    void osdGpuClose()
    {
        osdGpuEnd();
        if (!g_ps2OsdGsIdleFn.load(std::memory_order_relaxed))
            g_ps2OsdGsIdleFn = &Impl::osdGsIdle;
        Ps2OsdGsCounters &o = ps2OsdGs();
        size_t done = 0;
        for (; done < osdPend.size(); ++done)
        {
            const OsdQ &q = osdPend[done];
            GLint av = 0;
            glGetQueryObjectiv(q.timed ? q.time : q.ps, GL_QUERY_RESULT_AVAILABLE, &av);
            if (!av && (q.timed || q.pipe))
                break;
            uint64_t ns = 0, vs = 0, ps = 0;
            if (q.timed)
                glGetQueryObjectui64v(q.time, GL_QUERY_RESULT, &ns);
            if (q.pipe)
            {
                glGetQueryObjectui64v(q.vs, GL_QUERY_RESULT, &vs);
                glGetQueryObjectui64v(q.ps, GL_QUERY_RESULT, &ps);
                o.vsInv.fetch_add(vs, std::memory_order_relaxed);
                o.psInv.fetch_add(ps, std::memory_order_relaxed);
            }
            if (q.timed)
            {
                o.gpuNs.fetch_add(ns, std::memory_order_relaxed);
                o.gpuTiming = true;
            }
            osdFree.push_back(q);
        }
        osdPend.erase(osdPend.begin(), osdPend.begin() + static_cast<std::ptrdiff_t>(done));
        if (osdPend.size() > 4096u) // a GPU nao respondeu: descarta (nao cresce sem limite)
        {
            osdFree.insert(osdFree.end(), osdPend.begin(), osdPend.end());
            osdPend.clear();
        }
    }
    // contadores do gst somados no OSD (o gst so zera com PS2_GL_STATS=1, a cada 5 s)
    GlStats osdLast{};
    uint32_t osdMemTick = 0;
    void osdPublish()
    {
        Ps2OsdGsCounters &o = ps2OsdGs();
        auto add = [](std::atomic<uint64_t> &a, uint64_t now, uint64_t last) { if (now > last) a.fetch_add(now - last, std::memory_order_relaxed); };
        add(o.batches, gst.batches, osdLast.batches);
        add(o.draws, gst.draws, osdLast.draws);
        add(o.verts, gst.verts, osdLast.verts);
        add(o.uploads, gst.uploads, osdLast.uploads);
        add(o.uploadBytes, gst.uploadBytes, osdLast.uploadBytes);
        add(o.newTex, gst.newTex, osdLast.newTex);
        add(o.downloads, gst.downloads, osdLast.downloads);
        add(o.copies, gst.blits + gst.views, osdLast.blits + osdLast.views);
        osdLast = gst;
        o.presents.fetch_add(1u, std::memory_order_relaxed);
        if ((osdMemTick++ & 15u) == 0u)
        {
            size_t targetBytes = 0;
            for (const auto &kv : targets)
                targetBytes += static_cast<size_t>(kv.second.texW) * S * kTargetH * S * 4u;
            o.texBytes = texBytes;
            o.texCount = texByContent.size();
            o.targetBytes = targetBytes;
            o.targetCount = targets.size();
        }
    }
    void gpuCat(int c)
    {
        if (c >= 0)
            osdGpuOpen();
        if (!statsOn() || !glBeginQuery)
            return;
        if (c >= 0)
            ++gpuCnt[c];
        if (c == gpuCur)
            return;
        if (gpuCur >= 0)
        {
            glEndQuery(GL_TIME_ELAPSED);
            gpuPend.push_back({gpuCur, gpuQ});
        }
        gpuCur = c;
        if (c < 0)
            return;
        if (gpuFree.empty())
        {
            GLuint q[64];
            glGenQueries(64, q);
            gpuFree.insert(gpuFree.end(), q, q + 64);
        }
        gpuQ = gpuFree.back();
        gpuFree.pop_back();
        glBeginQuery(GL_TIME_ELAPSED, gpuQ);
    }
    void gpuPoll()
    {
        while (gpuPendHead < gpuPend.size())
        {
            const auto [cat, q] = gpuPend[gpuPendHead];
            GLint av = 0;
            glGetQueryObjectiv(q, GL_QUERY_RESULT_AVAILABLE, &av);
            if (!av)
                break;
            uint64_t ns = 0;
            glGetQueryObjectui64v(q, GL_QUERY_RESULT, &ns);
            gpuNs[cat] += ns;
            ps2OsdGs().gpuNs.fetch_add(ns, std::memory_order_relaxed); // OSD com PS2_GL_STATS=1
            gpuFree.push_back(q);
            ++gpuPendHead;
        }
        if (gpuPendHead == gpuPend.size())
        {
            gpuPend.clear();
            gpuPendHead = 0;
        }
    }
    void statsTick()
    {
        checkGlErrors();
        osdGpuClose();
        osdPublish();
        if (ps2OsdWantGpu())
            ps2OsdGs().gpuFrames.fetch_add(1u, std::memory_order_relaxed); // presents medidos (divisor do OSD)
        if (!statsOn())
            return;
        gpuCat(-1); // fecha a cada present: a espera pelo proximo quadro nao conta
        gpuPoll();
        ps2OsdGs().gpuTiming = true;
        static auto s_t0 = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        const double secs = std::chrono::duration<double>(now - s_t0).count();
        if (secs < 5.0)
            return;
        std::fprintf(stderr, "[GL stats] por s: lotes %.0f, draws %.0f, vertices %.0fk, uniforms %.0f, ligacoes %.0f, VBO orfao %.0f | "
                             "texturas novas %.0f, subidas %.0f (%.1f MB), descidas %.0f, copias de vista %.0f, blits %.0f, transferencias %.0f em %.0f pedacos, pela GPU %.0f (%.0f blocos), alpha settled %.0f\n",
                     gst.batches / secs, gst.draws / secs, gst.verts / secs / 1000.0, gst.uniforms / secs, gst.binds / secs, gst.orphans / secs,
                     gst.newTex / secs, gst.uploads / secs, gst.uploadBytes / secs / 1048576.0, gst.downloads / secs, gst.views / secs,
                     gst.blits / secs, gst.xfers / secs, gst.xferChunks / secs,
                     gst.scatters / secs, gst.scatterRects / secs, gst.settled / secs);
        static const char *kGcName[GC_N] = {"desenho", "desenho lendo alvo", "copia do destino", "subida", "espalha CPU",
                                            "transferencia", "vista", "descida", "present"};
        std::fprintf(stderr, "[GL gpu] ms de GPU por s:");
        for (int c = 0; c < GC_N; ++c)
            std::fprintf(stderr, " %s %.0f (%.0f/s, %.0f Mpx)%s", kGcName[c], gpuNs[c] / 1e6 / secs, gpuCnt[c] / secs,
                         gpuPix[c] / 1e6 / secs, c + 1 < GC_N ? "," : "\n");
        std::fill(std::begin(gpuPix), std::end(gpuPix), 0.0);
        std::fprintf(stderr, "[GL bilinear] Mpx/s: placa %.0f, TEXA %.0f, regiao %.0f, alvo %.0f, Z %.0f, origem %.0f\n", linPix[0] / 1e6 / secs,
                     linPix[1] / 1e6 / secs, linPix[2] / 1e6 / secs, linPix[3] / 1e6 / secs, linPix[4] / 1e6 / secs, linPix[5] / 1e6 / secs);
        std::fill(std::begin(linPix), std::end(linPix), 0.0);
        std::fill(std::begin(gpuNs), std::end(gpuNs), 0ull);
        std::fill(std::begin(gpuCnt), std::end(gpuCnt), 0ull);
        gst = GlStats{};
        osdLast = GlStats{};
        s_t0 = now;
    }

    // Erro do OpenGL (falta de memoria da placa = texturas pretas/brancas e piscadas): no stderr, 1x por segundo no
    // maximo, com o tamanho do cache de texturas e dos alvos para saber quem encheu a memoria.
    void checkGlErrors()
    {
        static auto s_last = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - s_last < std::chrono::seconds(1))
            return;
        s_last = now;
        GLenum err = glGetError();
        if (err == GL_NO_ERROR)
            return;
        static uint32_t s_logs = 0;
        uint32_t more = 0;
        while (glGetError() != GL_NO_ERROR && more < 16u)
            ++more;
        if (s_logs >= 50u)
            return;
        ++s_logs;
        size_t targetBytes = 0;
        for (const auto &kv : targets)
            targetBytes += static_cast<size_t>(kv.second.texW) * S * kTargetH * S * 4u;
        std::fprintf(stderr, "[GS gl] erro OpenGL 0x%x%s (+%u) | texturas %zu (%.1f MB), alvos %zu (%.1f MB), escala %dx\n", err,
                     err == 0x0505 ? " (sem memoria na placa)" : "", more, texByContent.size(), texBytes / 1048576.0, targets.size(),
                     targetBytes / 1048576.0, S);
    }

    explicit Impl(GSCpuBackend &m) : mem(m) {}

    // ------------------------------------------------------------ inicializacao
    bool ensure()
    {
        if (tried)
            return ok;
        tried = true;
        ctx = std::make_unique<GlContext>();
        if (!ctx->create() || !loadGl())
        {
            std::fprintf(stderr, "[GS gl] nao consegui criar o contexto OpenGL 3.3: usando o rasterizador de CPU\n");
            return ok = false;
        }
        std::fprintf(stderr, "[GS gl] OpenGL %s | %s | %s\n", reinterpret_cast<const char *>(glGetString(GL_VERSION)),
                     reinterpret_cast<const char *>(glGetString(GL_RENDERER)), reinterpret_cast<const char *>(glGetString(GL_VENDOR)));
        // Padrao (PS2_GL_HWDEPTH=0 desliga): a profundidade sai da geometria (gl_Position.z, glClipControl 0..1) e o shader nao escreve
        // gl_FragDepth: a placa volta a descartar pixels escondidos antes do shader (early-Z).
        std::string vsSrc = kVertexShader, fsSrc = kFragmentShader;
        {
            const char *e = std::getenv("PS2_GL_HWDEPTH");
            using ClipControlFn = void(PS2GL_APIENTRY *)(GLenum, GLenum);
            auto clipControl = reinterpret_cast<ClipControlFn>(glProc("glClipControl"));
            if (!(e && e[0] == '0') && clipControl)
            {
                clipControl(0x8CA1 /*GL_LOWER_LEFT*/, 0x935F /*GL_ZERO_TO_ONE*/);
                const std::string vOld = "gl_Position = vec4(p, 0.0, 1.0);", fOld = "gl_FragDepth = v_z;";
                const size_t vp = vsSrc.find(vOld), fp = fsSrc.find(fOld);
                if (vp != std::string::npos && fp != std::string::npos)
                {
                    vsSrc.replace(vp, vOld.size(), "gl_Position = vec4(p, a_pos.z, 1.0);");
                    fsSrc.replace(fp, fOld.size(), "");
                    std::fprintf(stderr, "[GS gl] profundidade pela geometria (early-Z)\n");
                }
            }
        }
        // [diag] PS2_GL_EXP=nofilter (sem bilinear) | flat (so a cor do vertice): mede o custo por pixel do shader
        if (const char *x = std::getenv("PS2_GL_EXP"))
        {
            const std::string mode = x;
            if (mode == "nofilter")
                for (size_t k = 0; (k = fsSrc.find("if (u_linear == 0)", k)) != std::string::npos;)
                    fsSrc.replace(k, 18, "if (true)");
            else if (mode == "flat")
            {
                const size_t m = fsSrc.find("void main()");
                const size_t br = m == std::string::npos ? m : fsSrc.find('{', m);
                if (br != std::string::npos)
                    fsSrc.insert(br + 1, fsSrc.find("gl_FragDepth = v_z;") != std::string::npos
                                             ? " o_col = v_col / 255.0; o_fac = vec4(1.0); gl_FragDepth = v_z; return;"
                                             : " o_col = v_col / 255.0; o_fac = vec4(1.0); return;");
            }
            std::fprintf(stderr, "[GS gl] experimento do shader: %s\n", x);
        }
        const GLuint vs = compileShader(GL_VERTEX_SHADER, vsSrc.c_str());
        const GLuint fs = compileShader(GL_FRAGMENT_SHADER, fsSrc.c_str());
        if (!vs || !fs)
            return ok = false;
        program = glCreateProgram();
        glAttachShader(program, vs);
        glAttachShader(program, fs);
        glLinkProgram(program);
        GLint linked = 0;
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
        glDeleteShader(vs);
        glDeleteShader(fs);
        if (!linked)
        {
            char log[4096] = {};
            glGetProgramInfoLog(program, sizeof(log) - 1, nullptr, log);
            std::fprintf(stderr, "[GS gl] erro ao ligar o programa:\n%s\n", log);
            return ok = false;
        }
        glUseProgram(program);
#define PS2GL_UNIFORM(field, name) u.field = glGetUniformLocation(program, name);
        PS2GL_UNIFORM(targetSize, "u_targetSize")
        PS2GL_UNIFORM(tex, "u_tex")
        PS2GL_UNIFORM(tme, "u_tme")
        PS2GL_UNIFORM(iip, "u_iip")
        PS2GL_UNIFORM(coordMode, "u_coordMode")
        PS2GL_UNIFORM(linear, "u_linear")
        PS2GL_UNIFORM(tfx, "u_tfx")
        PS2GL_UNIFORM(tcc, "u_tcc")
        PS2GL_UNIFORM(texSize, "u_texSize")
        PS2GL_UNIFORM(texOrigin, "u_texOrigin")
        PS2GL_UNIFORM(wrap, "u_wrap")
        PS2GL_UNIFORM(region, "u_region")
        PS2GL_UNIFORM(texaMode, "u_texaMode")
        PS2GL_UNIFORM(texDepth, "u_texDepth")
        PS2GL_UNIFORM(texa, "u_texa")
        PS2GL_UNIFORM(ate, "u_ate")
        PS2GL_UNIFORM(atst, "u_atst")
        PS2GL_UNIFORM(aref, "u_aref")
        PS2GL_UNIFORM(afailPass, "u_afailPass")
        PS2GL_UNIFORM(fge, "u_fge")
        PS2GL_UNIFORM(fogCol, "u_fogCol")
        PS2GL_UNIFORM(fba, "u_fba")
        PS2GL_UNIFORM(shaderBlend, "u_shaderBlend")
        PS2GL_UNIFORM(blendFix, "u_blendFix")
        PS2GL_UNIFORM(fix, "u_fix")
        PS2GL_UNIFORM(pabe, "u_pabe")
        PS2GL_UNIFORM(fb16, "u_fb16")
        PS2GL_UNIFORM(pixOff, "u_pixOff")
        PS2GL_UNIFORM(texScale, "u_texScale")
        PS2GL_UNIFORM(dst, "u_dst")
        PS2GL_UNIFORM(dstRead, "u_dstRead")
        PS2GL_UNIFORM(blendSel, "u_blendSel")
        PS2GL_UNIFORM(texNative, "u_texNative")
        PS2GL_UNIFORM(dstNative, "u_dstNative")
#undef PS2GL_UNIFORM
        glUniform1i(u.tex, 0);
        glUniform1i(u.dst, 1);
        {
            // PS2_GL_HWFILTER=0: bilinear sempre no shader (4 leituras + contas por pixel; em 5x era o maior custo)
            const char *e = std::getenv("PS2_GL_HWFILTER");
            hwFilter = !(e && e[0] == '0') && glGenSamplers && glBindSampler && glSamplerParameteri;
            glUniform1i(glGetUniformLocation(program, "u_hwFilter"), hwFilter ? 1 : 0);
            if (hwFilter)
            {
                glGenSamplers(4, linearSamplers);
                for (int k = 0; k < 4; ++k)
                {
                    glSamplerParameteri(linearSamplers[k], GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                    glSamplerParameteri(linearSamplers[k], GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    glSamplerParameteri(linearSamplers[k], GL_TEXTURE_WRAP_S, (k & 1) ? GL_CLAMP_TO_EDGE : GL_REPEAT);
                    glSamplerParameteri(linearSamplers[k], GL_TEXTURE_WRAP_T, (k & 2) ? GL_CLAMP_TO_EDGE : GL_REPEAT);
                }
            }
        }
        glUniform2f(u.targetSize, static_cast<float>(kTargetW), static_cast<float>(kTargetH));
        glUniform1f(u.pixOff, 0.5f);
        {
            const GLuint vvs = compileShader(GL_VERTEX_SHADER, kViewVertexShader);
            const GLuint vfs = compileShader(GL_FRAGMENT_SHADER, kViewFragmentShader);
            if (vvs && vfs)
            {
                viewProgram = glCreateProgram();
                glAttachShader(viewProgram, vvs);
                glAttachShader(viewProgram, vfs);
                glLinkProgram(viewProgram);
                GLint vlinked = 0;
                glGetProgramiv(viewProgram, GL_LINK_STATUS, &vlinked);
                if (!vlinked)
                {
                    char log[4096] = {};
                    glGetProgramInfoLog(viewProgram, sizeof(log) - 1, nullptr, log);
                    std::fprintf(stderr, "[GS gl] copia entre vistas desligada (erro ao ligar):\n%s\n", log);
                    viewProgram = 0;
                }
            }
            if (vvs)
                glDeleteShader(vvs);
            if (vfs)
                glDeleteShader(vfs);
            if (viewProgram)
            {
                uvDstG = glGetUniformLocation(viewProgram, "u_dstG");
                uvSrcG = glGetUniformLocation(viewProgram, "u_srcG");
                uvSrcRows = glGetUniformLocation(viewProgram, "u_srcRows");
                uvScale = glGetUniformLocation(viewProgram, "u_scale");
                glUseProgram(viewProgram);
                glUniform1i(glGetUniformLocation(viewProgram, "u_src"), 0);
                glUniform1i(uvScale, 1);
                glUseProgram(program);
            }
            glGenVertexArrays(1, &emptyVao);
        }
        {
            const GLuint svs = compileShader(GL_VERTEX_SHADER, kViewVertexShader);
            const GLuint sfs = compileShader(GL_FRAGMENT_SHADER, kScatterFragmentShader);
            if (svs && sfs)
            {
                scatProgram = glCreateProgram();
                glAttachShader(scatProgram, svs);
                glAttachShader(scatProgram, sfs);
                glLinkProgram(scatProgram);
                GLint slinked = 0;
                glGetProgramiv(scatProgram, GL_LINK_STATUS, &slinked);
                if (!slinked)
                {
                    char log[4096] = {};
                    glGetProgramInfoLog(scatProgram, sizeof(log) - 1, nullptr, log);
                    std::fprintf(stderr, "[GS gl] subida de blocos pela GPU desligada (erro ao ligar):" "\n%s\n", log);
                    scatProgram = 0;
                }
            }
            if (svs)
                glDeleteShader(svs);
            if (sfs)
                glDeleteShader(sfs);
            if (scatProgram)
            {
                usOrg = glGetUniformLocation(scatProgram, "u_org");
                usDepth = glGetUniformLocation(scatProgram, "u_depth");
                usScale = glGetUniformLocation(scatProgram, "u_scale");
                usNoMask = glGetUniformLocation(scatProgram, "u_noMask");
                glUseProgram(scatProgram);
                glUniform1i(glGetUniformLocation(scatProgram, "u_src"), 0);
                glUniform1i(glGetUniformLocation(scatProgram, "u_mask"), 1);
                glUniform1i(usScale, 1);
                glUniform1i(usNoMask, 0);
                glUseProgram(program);
                auto make = [&](GLenum fmt, GLenum pixFmt, GLenum type, int w, int h)
                {
                    GLuint t = 0;
                    glGenTextures(1, &t);
                    glBindTexture(GL_TEXTURE_2D, t);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
                    glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(fmt), w, h, 0, pixFmt, type, nullptr);
                    return t;
                };
                scatColor = make(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, kTargetW, kTargetH);
                scatDepth = make(GL_R32F, GL_RED, GL_FLOAT, kTargetW, kTargetH);
                scatMask = make(GL_R8, GL_RED, GL_UNSIGNED_BYTE, kTargetW / 8, kTargetH);
                glBindTexture(GL_TEXTURE_2D, 0);
            }
        }
        downProgram = linkSimple(kDownFragmentShader, "descida na resolucao interna");
        if (downProgram)
        {
            udOrg = glGetUniformLocation(downProgram, "u_org");
            udScale = glGetUniformLocation(downProgram, "u_scale");
            glUseProgram(downProgram);
            glUniform1i(glGetUniformLocation(downProgram, "u_src"), 0);
        }
        presentProgram = linkSimple(kPresentFragmentShader, "imagem pela GPU");
        if (presentProgram)
        {
            upOrg = glGetUniformLocation(presentProgram, "u_org");
            glUseProgram(presentProgram);
            glUniform1i(glGetUniformLocation(presentProgram, "u_src"), 0);
        }
        glUseProgram(program);
        {
            GLint maxTex = 0;
            glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTex);
            maxScale = std::clamp(maxTex / kTargetW, 1, kPs2MaxRenderScale);
            // a resolucao interna maior precisa da subida por desenho (scatter), da descida pela GPU e da imagem ir
            // direto para a janela (contexto compartilhado)
            if (!scatProgram || !downProgram || !presentProgram || !ctx->shared)
                maxScale = 1;
#if defined(_WIN32)
            GpuPresentShared &g = gpuShared();
            std::lock_guard<std::mutex> lock(g.m);
            g.shared = ctx->shared && presentProgram != 0;
#endif
        }

        glGenVertexArrays(1, &vao);
        glBindVertexArray(vao);
        glGenBuffers(1, &vbo);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, 0, sizeof(Vertex), reinterpret_cast<const void *>(0));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, 0, sizeof(Vertex), reinterpret_cast<const void *>(12));
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(2, 3, GL_FLOAT, 0, sizeof(Vertex), reinterpret_cast<const void *>(16));
        glEnableVertexAttribArray(3);
        glVertexAttribPointer(3, 1, GL_FLOAT, 0, sizeof(Vertex), reinterpret_cast<const void *>(28));
        glDisable(GL_CULL_FACE);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glActiveTexture(GL_TEXTURE0);
        S = wantedScale();
        applyScaleUniforms();
        ps2VideoSettings().activeScale = S;
        ps2VideoSettings().maxScale = maxScale;
        if (S > 1)
            std::fprintf(stderr, "[GS gl] resolucao interna %dx\n", S);
        const GLenum err = glGetError();
        if (err != GL_NO_ERROR)
            std::fprintf(stderr, "[GS gl] erro OpenGL 0x%x na inicializacao\n", err);
        std::fprintf(stderr, "[GS gl] desenhando pela GPU (PS2_GS_RENDERER=cpu volta para a CPU)\n");
        return ok = true;
    }

    // Programa de um triangulo que cobre o alvo (kViewVertexShader) com o fragment shader dado; 0 se nao der.
    GLuint linkSimple(const char *fragSrc, const char *what)
    {
        const GLuint vs = compileShader(GL_VERTEX_SHADER, kViewVertexShader);
        const GLuint fs = compileShader(GL_FRAGMENT_SHADER, fragSrc);
        GLuint p = 0;
        if (vs && fs)
        {
            p = glCreateProgram();
            glAttachShader(p, vs);
            glAttachShader(p, fs);
            glLinkProgram(p);
            GLint linked = 0;
            glGetProgramiv(p, GL_LINK_STATUS, &linked);
            if (!linked)
            {
                char log[4096] = {};
                glGetProgramInfoLog(p, sizeof(log) - 1, nullptr, log);
                std::fprintf(stderr, "[GS gl] %s desligada (erro ao ligar):\n%s\n", what, log);
                p = 0;
            }
        }
        if (vs)
            glDeleteShader(vs);
        if (fs)
            glDeleteShader(fs);
        return p;
    }

    // Escala pedida: janela do F1 (ps2recomp_settings.ini) ou PS2_GL_SCALE=N, que manda (testes). [diag]
    // PS2_GL_SCALE_AT="segundos:escala,...": troca a escala nesses momentos (teste da troca em tempo real).
    int wantedScale() const
    {
        static const int s_env = []
        {
            const char *e = std::getenv("PS2_GL_SCALE");
            return e ? std::atoi(e) : 0;
        }();
        static const std::vector<std::pair<double, int>> s_at = []
        {
            std::vector<std::pair<double, int>> v;
            if (const char *e = std::getenv("PS2_GL_SCALE_AT"))
                for (const char *p = e; *p;)
                {
                    double t = 0.0;
                    int sc = 0;
                    if (std::sscanf(p, "%lf:%d", &t, &sc) == 2)
                        v.push_back({t, sc});
                    const char *c = std::strchr(p, ',');
                    if (!c)
                        break;
                    p = c + 1;
                }
            return v;
        }();
        int want = s_env > 0 ? s_env : ps2VideoSettings().renderScale.load(std::memory_order_relaxed);
        if (g_ps2MovieActive.load(std::memory_order_relaxed))
        {
            const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            if (now - g_ps2MovieLastPictureMs.load(std::memory_order_relaxed) < 10000) // garantia se o jogo nao fechar o filme
                return 1;
        }
        if (!s_at.empty())
        {
            static const auto s_t0 = std::chrono::steady_clock::now();
            const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - s_t0).count();
            for (const auto &a : s_at)
                if (t >= a.first)
                    want = a.second;
        }
        return std::clamp(want, 1, maxScale);
    }

    void applyScaleUniforms()
    {
        glUseProgram(program);
        glUniform1f(u.pixOff, 0.5f / static_cast<float>(S));
        if (viewProgram)
        {
            glUseProgram(viewProgram);
            glUniform1i(uvScale, S);
        }
        if (scatProgram)
        {
            glUseProgram(scatProgram);
            glUniform1i(usScale, S);
        }
        if (downProgram)
        {
            glUseProgram(downProgram);
            glUniform1i(udScale, S);
        }
        glUseProgram(program);
        glDirty = true;
        uValid = false;
    }

    // A escala mudou na janela do F1: o desenho da GPU desce para a VRAM na escala velha e os alvos sao recriados (sobem
    // da VRAM na nova). Em tempo real, sem reiniciar o jogo.
    void checkScale()
    {
        const int want = wantedScale();
        if (want == S)
            return;
        syncAllToVram();
        destroyAll();
        if (copyTex)
            glDeleteTextures(1, &copyTex);
        copyTex = 0;
        copyW = 0;
        if (dstTex)
            glDeleteTextures(1, &dstTex);
        dstTex = 0;
        dstW = 0;
        S = want;
        applyScaleUniforms();
        ps2VideoSettings().activeScale = S;
        std::fprintf(stderr, "[GS gl] resolucao interna %dx (alvos de ate %dx%d)\n", S, kTargetW * S, kTargetH * S);
    }

    // Largura da textura de um alvo, em pixels da GS: na nativa 1024 (como sempre; desenho alem do FBW * 64 fica na
    // textura), na resolucao interna so o FBW * 64 (a 4x um alvo de 1024 sao 64 MB).
    uint32_t texWidthFor(uint32_t fbw) const
    {
        return S == 1 ? static_cast<uint32_t>(kTargetW) : std::clamp<uint32_t>(fbw * 64u, 64u, static_cast<uint32_t>(kTargetW));
    }

    GLuint newTexture(bool depth, uint32_t w)
    {
        std::vector<FreeTex> &pool = freeTex[depth ? 1 : 0];
        for (size_t i = pool.size(); i-- > 0;)
            if (pool[i].w == w)
            {
                const GLuint t = pool[i].tex; // mesmo tamanho e formato; o conteudo sobe da VRAM antes do uso
                pool.erase(pool.begin() + static_cast<std::ptrdiff_t>(i));
                return t;
            }
        GLuint t = 0;
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D, t);
        gc.tex = ~0u;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        const GLsizei tw = static_cast<GLsizei>(w) * S, th = kTargetH * S;
        if (depth)
            glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, tw, th, 0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
        else
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, tw, th, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        return t;
    }

    void destroyAll()
    {
        if (!ok)
            return;
        flushBatch();
        for (auto &kv : targets)
            glDeleteTextures(1, &kv.second.tex);
        lastTarget[0] = lastTarget[1] = nullptr;
        targets.clear();
        for (std::vector<FreeTex> &pool : freeTex)
        {
            for (const FreeTex &t : pool)
                glDeleteTextures(1, &t.tex);
            pool.clear();
        }
        for (auto &kv : fbos)
            glDeleteFramebuffers(1, &kv.second);
        fbos.clear();
        glDirty = true;
        for (auto &kv : texByContent)
        {
            glDeleteTextures(1, &kv.second.tex);
            ps2texrep::cancel(kv.second.replJob);
        }
        texByContent.clear();
        texBytes = 0;
        texFast.clear();
        pageGen.fill(0u);
        ++pageEpoch;
        lastTex.valid = false;
        readOk.clear();
        xferPrecise.clear();
        hasLastPresent = false;
        ++readGen;
    }

    GLuint fboFor(GLuint color, GLuint depth)
    {
        const uint64_t key = (static_cast<uint64_t>(color) << 32) | depth;
        auto it = fbos.find(key);
        if (it != fbos.end())
            return it->second;
        GLuint f = 0;
        glGenFramebuffers(1, &f);
        glBindFramebuffer(GL_FRAMEBUFFER, f);
        glDirty = true;
        if (color)
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
        else
        {
            // so Z (descida, subida por desenho, copia cor -> Z24)
            glDrawBuffer(GL_NONE);
            glReadBuffer(GL_NONE);
        }
        if (depth)
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            std::fprintf(stderr, "[GS gl] framebuffer incompleto (cor %u, Z %u)\n", color, depth);
        fbos.emplace(key, f);
        return f;
    }

    // ------------------------------------------------------------ alvos (FRAME / ZBUF)
    static double zScale(uint32_t zpsm)
    {
        if (zpsm == GS_PSM_Z32)
            return 4294967296.0;
        if (zpsm == GS_PSM_Z24)
            return 16777216.0;
        return 65536.0;
    }

    PageSpan spanOf(const Target &t, uint32_t rows) const
    {
        return pageSpan(t.fbp, t.fbw, t.psm, rows, 0u, false);
    }

    void bumpPages(const PageSpan &s)
    {
        for (uint32_t p = s.first; p < s.last; ++p)
            ++pageGen[p % kPages];
        if (s.first < s.last)
            ++pageEpoch;
    }

    PageSpan dirtySpanOf(const Target &t) const
    {
        return pageSpanRows(t.fbp, t.fbw, t.psm, t.dirtyY0, std::min<uint32_t>(t.dirtyY1, kTargetH));
    }

    // Linhas do alvo cujas paginas caem em s (por linha de paginas); false se nenhuma.
    bool rowsInSpan(const Target &t, const PageSpan &s, uint32_t &y0, uint32_t &y1) const
    {
        const PsmGeom g = psmGeom(t.psm);
        const uint32_t ppr = std::max<uint32_t>(1u, (std::max<uint32_t>(t.fbw, 1u) * 64u) / g.pw);
        if (s.last <= t.fbp || s.last <= s.first)
            return false;
        const uint32_t k0 = (std::max(s.first, t.fbp) - t.fbp) / ppr;
        const uint32_t k1 = (s.last - 1u - t.fbp) / ppr + 1u;
        y0 = std::min<uint32_t>(k0 * g.ph, kTargetH);
        y1 = std::min<uint32_t>(k1 * g.ph, kTargetH);
        return y1 > y0;
    }

    void markStaleRows(Target &t, uint32_t y0, uint32_t y1)
    {
        if (y1 <= y0)
            return;
        if (t.staleY1 <= t.staleY0)
        {
            t.staleY0 = y0;
            t.staleY1 = y1;
        }
        else
        {
            t.staleY0 = std::min(t.staleY0, y0);
            t.staleY1 = std::max(t.staleY1, y1);
        }
    }

    // [diag] PS2_GL_SYNCLOG=<s>: a partir de s segundos, uma linha por descida GPU -> VRAM com o motivo (ate 400).
    const char *syncWhy = "?";
    char syncWhyBuf[96] = {};
    uint64_t clutGen = 0, clutHashGen = ~0ull, clutHash = 0; // geracao da CLUT (LoadClut) e o hash dela
    // O motivo so e formatado com o log ligado: o snprintf em todo decodedTexture/transferencia era ~18% da
    // thread da GS na luta do UN5 (o wcstol/Gettnames do perfil sao o snprintf do CRT).
    static bool syncLogOn()
    {
        static const bool s_on = std::getenv("PS2_GL_SYNCLOG") != nullptr;
        return s_on;
    }
    void syncLog(const Target &t, uint32_t y0, uint32_t y1)
    {
        // [diag] PS2_GL_SYNCLOG=1: a cada 5 s, quantas descidas GPU -> VRAM houve por motivo e alvo (com as linhas).
        static const bool s_on = std::getenv("PS2_GL_SYNCLOG") != nullptr;
        if (!s_on)
            return;
        struct Agg
        {
            uint32_t n = 0;
            uint64_t rows = 0;
        };
        static std::map<std::string, Agg> s_agg;
        static auto s_t0 = std::chrono::steady_clock::now();
        char key[192];
        // o motivo sem a posicao/tamanho exatos (agrupa transferencias do mesmo destino)
        std::string why = syncWhy;
        const size_t cut = why.find(" em ");
        if (cut != std::string::npos)
            why.resize(cut);
        std::snprintf(key, sizeof(key), "%s | alvo fbp=%u psm=0x%x %s", why.c_str(), t.fbp, t.psm, t.depth ? "Z" : "cor");
        Agg &a = s_agg[key];
        ++a.n;
        a.rows += y1 - y0;
        const auto now = std::chrono::steady_clock::now();
        const double secs = std::chrono::duration<double>(now - s_t0).count();
        if (secs >= 5.0)
        {
            uint32_t total = 0;
            for (auto &kv : s_agg)
                total += kv.second.n;
            std::fprintf(stderr, "[GL desce] %.1f descidas/s:\n", total / secs);
            std::vector<std::pair<uint32_t, std::string>> top;
            for (auto &kv : s_agg)
                top.push_back({kv.second.n, kv.first});
            std::sort(top.rbegin(), top.rend());
            for (size_t k = 0; k < top.size() && k < 8; ++k)
                std::fprintf(stderr, "[GL desce]   %6.1f/s (%llu linhas/s) %s\n", top[k].first / secs,
                             static_cast<unsigned long long>(s_agg[top[k].second].rows / secs), top[k].second.c_str());
            s_agg.clear();
            s_t0 = now;
        }
    }

    // Linhas [y0, y0 + h) x colunas [0, w) de um alvo na resolucao interna, em pixels da GS (cor RGBA8 ou Z em float):
    // a GPU reduz para uma textura nativa e so ela e lida.
    void readScaled(const Target &t, uint32_t y0, uint32_t w, uint32_t h, void *out)
    {
        GLuint &dst = t.depth ? downDepth : downColor;
        if (!dst)
        {
            glGenTextures(1, &dst);
            glBindTexture(GL_TEXTURE_2D, dst);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
            if (t.depth)
                glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, kTargetW, kTargetH, 0, GL_RED, GL_FLOAT, nullptr);
            else
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kTargetW, kTargetH, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        }
        glDirty = true;
        glUseProgram(downProgram);
        glBindVertexArray(emptyVao);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, t.tex);
        glUniform2i(udOrg, 0, static_cast<GLint>(y0));
        glBindFramebuffer(GL_FRAMEBUFFER, fboFor(dst, 0));
        glViewport(0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h));
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h));
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDepthMask(0);
        glColorMask(1, 1, 1, 1);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glReadPixels(0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h), t.depth ? GL_RED : GL_RGBA, t.depth ? GL_FLOAT : GL_UNSIGNED_BYTE, out);
        glBindVertexArray(vao);
        glUseProgram(program);
    }

    // GPU -> VRAM
    void download(Target &t)
    {
        gpuCat(GC_DOWN);
        uploadCpuRects(t); // o que a CPU escreveu por cima entra na textura antes: a descida nao pode desfaze-lo
        uint32_t y0 = t.dirtyY0, y1 = std::min<uint32_t>(t.dirtyY1, kTargetH);
        trimMaskedRows(t, y0, y1); // linhas que a CPU reescreveu inteiras depois do desenho: a VRAM ja vale
        if (!t.gpuDirty || y1 <= y0)
        {
            t.gpuDirty = false;
            t.dirtyY0 = t.dirtyY1 = 0u;
            maskReset(t);
            ++readGen;
            return;
        }
        syncLog(t, y0, y1);
        const PageSpan written = pageSpanRows(t.fbp, t.fbw, t.psm, y0, y1);
        // A outra vista (cor <-> Z) destas paginas, se desenhada antes, desce primeiro: este (mais novo) ganha na VRAM.
        for (auto &kv : targets)
        {
            Target &o = kv.second;
            if (o.depth != t.depth && o.gpuDirty && o.drawSeq < t.drawSeq && dirtySpanOf(o).overlaps(written))
                download(o);
        }
        flushBatch();
        const uint32_t w = std::min<uint32_t>(t.fbw * 64u, kTargetW);
        const uint32_t h = y1 - y0;
        scratch.resize(static_cast<size_t>(w) * h);
        if (t.depth)
        {
            std::vector<float> zf(static_cast<size_t>(w) * h);
            if (S > 1)
                readScaled(t, y0, w, h, zf.data());
            else
            {
                glBindFramebuffer(GL_READ_FRAMEBUFFER, fboFor(0, t.tex));
                glReadPixels(0, static_cast<GLint>(y0), static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_DEPTH_COMPONENT, GL_FLOAT, zf.data());
            }
            const double sc = zScale(t.psm);
            for (size_t i = 0; i < zf.size(); ++i)
                scratch[i] = static_cast<uint32_t>(std::min(static_cast<double>(zf[i]) * sc + 0.5, sc - 1.0));
        }
        else
        {
            const auto tr0 = std::chrono::steady_clock::now();
            if (S > 1)
                readScaled(t, y0, w, h, scratch.data());
            else
            {
                glBindFramebuffer(GL_READ_FRAMEBUFFER, fboFor(t.tex, 0));
                glReadPixels(0, static_cast<GLint>(y0), static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_RGBA, GL_UNSIGNED_BYTE, scratch.data());
            }
            msRead += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tr0).count();
            if (is16(t.psm))
                for (uint32_t &c : scratch)
                    c = ((c >> 3) & 0x1Fu) | (((c >> 11) & 0x1Fu) << 5) | (((c >> 19) & 0x1Fu) << 10) | ((c & 0x80000000u) ? 0x8000u : 0u);
        }
        const auto tw0 = std::chrono::steady_clock::now();
        mem.WriteVramRect(t.psm, t.fbp * 32u, std::max<uint32_t>(t.fbw, 1u), 0u, y0, w, h, scratch.data());
        ++gst.downloads;
        msWrite += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tw0).count();
        ++readbacks;
        bumpPages(written);
        t.gpuDirty = false;
        t.dirtyY0 = t.dirtyY1 = 0u;
        t.wroteHigh = false;
        maskReset(t);
        ++readGen;
        // A outra vista destas paginas (Z <-> cor no mesmo endereco) ficou atras da VRAM: sobe de novo antes do proximo
        // uso. Um alvo com desenho que a VRAM nao tem nao e marcado (perderia esse desenho).
        for (auto &kv : targets)
        {
            Target &o = kv.second;
            uint32_t sy0, sy1;
            if (o.depth != t.depth && !o.gpuDirty && rowsInSpan(o, written, sy0, sy1))
                markStaleRows(o, sy0, sy1);
        }
    }

    // Antes de usar t: a outra vista (cor <-> Z) das mesmas paginas, desenhada depois dele, desce para a VRAM (e o
    // download marca t para subir de novo). O UN5 copia o Z da cena para um FRAME em formato Z24 (fbp 480) e usa a
    // mesma area como ZBUF do volume de sombra; sem isso o teste de Z da sombra usava o Z de outro quadro.
    void syncAliases(Target &t, uint32_t rows)
    {
        // so as linhas deste uso (as carregadas podem ir ate 1024 e encostar no Z da cena)
        const PageSpan span = spanOf(t, rows);
        for (auto &kv : targets)
        {
            Target &o = kv.second;
            // cor <-> Z24 na GPU; o resto desce para a VRAM e t sobe de novo
            if (o.depth != t.depth && o.gpuDirty && o.drawSeq > t.drawSeq && dirtySpanOf(o).overlaps(span) && !copyView(o, t, rows))
                download(o);
        }
    }

    // VRAM -> GPU, linhas [y0, y1)
    void upload(Target &t, uint32_t y0, uint32_t y1)
    {
        y1 = std::min<uint32_t>(y1, kTargetH);
        if (y1 <= y0)
            return;
        flushBatch();
        uploadRect(t, 0u, y0, std::min<uint32_t>(std::max<uint32_t>(t.fbw, 1u) * 64u, kTargetW), y1 - y0);
    }

    // VRAM -> textura do alvo, um retangulo (pixels do alvo)
    void uploadRect(Target &t, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h)
    {
        gpuCat(GC_UPLOAD);
        scratch.resize(static_cast<size_t>(w) * h);
        // cor em Z24: a palavra inteira (o byte alto da VRAM fica no alfa, que um FRAME Z24 nao escreve), para a vista
        // CT32 da mesma memoria sair certa na copia pela GPU
        const uint32_t rpsm = (precise && !t.depth && t.psm == GS_PSM_Z24) ? GS_PSM_Z32 : t.psm;
        mem.ReadVramRect(rpsm, t.fbp * 32u, std::max<uint32_t>(t.fbw, 1u), x0, y0, w, h, scratch.data());
        glBindTexture(GL_TEXTURE_2D, t.tex);
        gc.tex = ~0u;
        ++gst.uploads;
        gst.uploadBytes += static_cast<uint64_t>(w) * h * 4u;
        if (t.depth)
        {
            // escala potencia de 2: arredondar o inteiro para float e multiplicar da o mesmo que dividir em double
            const float isc = static_cast<float>(1.0 / zScale(t.psm));
            auto &zf = scatZ;
            zf.resize(scratch.size());
            for (size_t i = 0; i < zf.size(); ++i)
                zf[i] = static_cast<float>(scratch[i]) * isc;
            if (S > 1)
            {
                // na resolucao interna cada texel vira S x S: sobe para a textura nativa do scatter e desenha
                glBindTexture(GL_TEXTURE_2D, scatDepth);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_RED, GL_FLOAT, zf.data());
                scatterDraw(t, x0, y0, w, h, true);
                return;
            }
            glTexSubImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(x0), static_cast<GLint>(y0), static_cast<GLsizei>(w), static_cast<GLsizei>(h),
                            GL_DEPTH_COMPONENT, GL_FLOAT, zf.data());
        }
        else
        {
            if (is16(t.psm))
                for (uint32_t &c : scratch)
                {
                    const uint32_t r = c & 31u, g = (c >> 5) & 31u, b = (c >> 10) & 31u;
                    c = ((r << 3) | (r >> 2)) | (((g << 3) | (g >> 2)) << 8) | (((b << 3) | (b >> 2)) << 16) | ((c & 0x8000u) ? 0x80000000u : 0u);
                }
            if (S > 1)
            {
                glBindTexture(GL_TEXTURE_2D, scatColor);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_RGBA, GL_UNSIGNED_BYTE, scratch.data());
                scatterDraw(t, x0, y0, w, h, true);
                return;
            }
            glTexSubImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(x0), static_cast<GLint>(y0), static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_RGBA,
                            GL_UNSIGNED_BYTE, scratch.data());
        }
    }

    // Deixa as linhas [0, rows) do alvo iguais ao que a GS tem.
    void prepare(Target &t, uint32_t rows)
    {
        rows = std::min<uint32_t>(rows, kTargetH);
        if (t.aliasEpoch != aliasEpoch || rows > t.aliasRows)
        {
            syncAliases(t, rows);
            t.aliasEpoch = aliasEpoch;
            t.aliasRows = std::max(t.aliasRows, rows);
        }
        uploadCpuRects(t);
        materialize(t, rows);
    }

    // Sobe da VRAM o que falta nas linhas [0, rows): alvo novo, linhas que a CPU reescreveu, linhas ainda nao usadas.
    void materialize(Target &t, uint32_t rows)
    {
        rows = std::min<uint32_t>(rows, kTargetH);
        if (t.stale)
        {
            const uint32_t all = std::max(rows, t.uploadedRows);
            upload(t, 0u, all);
            t.uploadedRows = all;
            t.stale = false;
            t.staleY0 = t.staleY1 = 0u;
            return;
        }
        if (t.staleY1 > t.staleY0)
        {
            // so as linhas que a CPU reescreveu (o resto pode ter desenho da GPU que a VRAM ainda nao tem)
            const uint32_t y1 = std::min(t.staleY1, t.uploadedRows);
            if (y1 > t.staleY0)
                upload(t, t.staleY0, y1);
            t.staleY0 = t.staleY1 = 0u;
        }
        if (rows > t.uploadedRows)
        {
            upload(t, t.uploadedRows, rows);
            t.uploadedRows = rows;
        }
    }

    Target &target(uint32_t fbp, uint32_t fbw, uint32_t psm, bool depth)
    {
        const uint64_t key = (static_cast<uint64_t>(fbp) << 1) | (depth ? 1u : 0u);
        const int slot = depth ? 1 : 0;
        auto it = targets.end();
        Target *found = nullptr;
        if (lastTarget[slot] && lastKey[slot] == key)
        {
            found = lastTarget[slot];
            if (found->fbw == fbw && found->psm == psm)
                return *found; // o mesmo alvo da primitiva anterior: o caso de quase todas
        }
        else if ((it = targets.find(key)) != targets.end())
            found = &it->second;
        if (found)
        {
            Target &t = *found;
            const int l0 = layout32(t.psm), l1 = layout32(psm);
            const bool same = depth ? t.psm == psm : ((precise && l0 >= 0 && l1 >= 0) ? l0 == l1 : is16(t.psm) == is16(psm));
            if (t.fbw == fbw && same)
            {
                t.psm = psm;
                lastKey[slot] = key;
                lastTarget[slot] = &t;
                return t; // caminho quente (2x por primitiva): sem construir um Target
            }
        }
        Target nt;
        nt.fbp = fbp;
        nt.fbw = fbw;
        nt.psm = psm;
        nt.depth = depth;
        if (found)
        {
            if (it == targets.end())
                it = targets.find(key);
            Target &t = *found;
            // Mesmo endereco com outro formato/largura: o desenho que so a GPU tem passa para o alvo novo pela GPU (vistas
            // de 32 bits) ou vai para a VRAM, e o alvo velho some. O UN5 alterna o fbp 480 a cada quadro entre Z24 de 256
            // (sombra) e CT32 de 128 (bloom): antes cada troca descia o alvo inteiro.
            nt.texW = texWidthFor(fbw);
            nt.tex = newTexture(depth, nt.texW);
            if (!remapView(t, nt))
                download(t);
            dropTarget(it);
        }
        else
        {
            nt.texW = texWidthFor(fbw);
            nt.tex = newTexture(depth, nt.texW);
        }
        if (fbw * 64u > static_cast<uint32_t>(kTargetW))
            GsTrace::note("gl-alvo-largo", "GL: alvo fbp=%u com fbw=%u (> %d pixels): cortado", fbp, fbw, kTargetW);
        return targets.emplace(key, std::move(nt)).first->second;
    }

    void dropTarget(std::map<uint64_t, Target>::iterator it)
    {
        flushBatch(); // o lote pendente pode usar a textura que vai sumir
        const GLuint tex = it->second.tex;
        std::vector<FreeTex> &pool = freeTex[it->second.depth ? 1 : 0];
        // na resolucao interna as texturas sao grandes: guarda menos
        if (pool.size() < (S >= 3 ? 3u : 8u))
            pool.push_back({tex, it->second.texW}); // a textura e os FBOs dela voltam no proximo alvo
        else
        {
            glDeleteTextures(1, &tex);
            glDirty = true; // a textura e os FBOs dela podem estar ligados
            for (auto f = fbos.begin(); f != fbos.end();)
            {
                if ((f->first >> 32) == tex || (f->first & 0xFFFFFFFFull) == tex)
                {
                    glDeleteFramebuffers(1, &f->second);
                    f = fbos.erase(f);
                }
                else
                    ++f;
            }
        }
        lastTarget[0] = lastTarget[1] = nullptr;
        targets.erase(it);
        ++readGen;
    }

    // Antes de a CPU ler a VRAM em [span): o que a GPU desenhou ali desce.
    void syncToVram(const PageSpan &span)
    {
        for (auto &kv : targets)
        {
            Target &t = kv.second;
            // so as linhas realmente desenhadas: com o scissor (as vezes a tela toda) o fb0 parecia cobrir
            // o fb112 e o Z, e cada Present/textura descia o alvo inteiro
            if (t.gpuDirty && pageSpanRows(t.fbp, t.fbw, t.psm, t.dirtyY0, t.dirtyY1).overlaps(span))
                download(t);
        }
    }

    // Depois de a CPU escrever na VRAM em [span): as linhas dos alvos ali sobem de novo antes do proximo uso. So
    // essas linhas: marcar o alvo inteiro fazia subir tudo da VRAM e perder o desenho da GPU fora delas (o UN5 guarda
    // texturas de 4 bits no byte alto do fb112, logo depois das linhas do fb0 lido como textura de 512 linhas).
    void invalidateFromVram(const PageSpan &span)
    {
        for (auto &kv : targets)
        {
            Target &t = kv.second;
            uint32_t y0, y1;
            if (t.xferSerial == xferSerial)
                continue; // a transferencia em curso entra por blocos (cpuRects), sem perder o desenho da GPU
            if (rowsInSpan(t, span, y0, y1))
            {
                y1 = std::min(y1, std::max(t.rows, t.uploadedRows));
                markStaleRows(t, y0, y1);
            }
        }
        bumpPages(span);
    }

    void syncAllToVram()
    {
        flushBatch();
        for (auto &kv : targets)
            download(kv.second);
    }

    // ------------------------------------------------------------ escrita da CPU x desenho da GPU, por bloco
    static constexpr uint32_t kMaskWords = static_cast<uint32_t>(kTargetW) / 8u / 64u;

    static_assert(kMaskWords == 2u);
    // Bits das colunas [x0, x1) (unidades de 8) nas 2 palavras de uma linha do cpuMask: calculados uma vez por retangulo,
    // nao a cada linha.
    struct MaskRow
    {
        uint64_t w0, w1;
    };
    static MaskRow maskRow(uint32_t x0, uint32_t x1)
    {
        const uint32_t u0 = x0 / 8u, u1 = (x1 + 7u) / 8u;
        const auto below = [](uint32_t u) { return u >= 64u ? ~0ull : (1ull << u) - 1ull; }; // unidades [0, u) da palavra
        MaskRow r;
        r.w0 = below(u1) & ~below(u0);
        r.w1 = below(u1 > 64u ? u1 - 64u : 0u) & ~below(u0 > 64u ? u0 - 64u : 0u);
        return r;
    }

    void maskSet(Target &t, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
    {
        x1 = std::min<uint32_t>(x1, kTargetW);
        y1 = std::min<uint32_t>(y1, kTargetH);
        if (x1 <= x0 || y1 <= y0)
            return;
        if (t.cpuMask.empty())
            t.cpuMask.assign(static_cast<size_t>(kTargetH) * kMaskWords, 0ull);
        const MaskRow m = maskRow(x0, x1);
        for (uint64_t *p = t.cpuMask.data() + y0 * kMaskWords, *end = t.cpuMask.data() + y1 * kMaskWords; p != end; p += kMaskWords)
        {
            p[0] |= m.w0;
            p[1] |= m.w1;
        }
        if (t.maskY1 <= t.maskY0)
        {
            t.maskY0 = y0;
            t.maskY1 = y1;
        }
        else
        {
            t.maskY0 = std::min(t.maskY0, y0);
            t.maskY1 = std::max(t.maskY1, y1);
        }
        ++readGen;
    }

    bool maskCovers(const Target &t, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) const
    {
        x1 = std::min<uint32_t>(x1, kTargetW);
        if (x1 <= x0 || y1 <= y0)
            return true;
        if (t.maskY1 <= t.maskY0 || y0 < t.maskY0 || y1 > t.maskY1)
            return false;
        const MaskRow m = maskRow(x0, x1);
        for (const uint64_t *p = t.cpuMask.data() + y0 * kMaskWords, *end = t.cpuMask.data() + y1 * kMaskWords; p != end; p += kMaskWords)
            if ((p[0] & m.w0) != m.w0 || (p[1] & m.w1) != m.w1)
                return false;
        return true;
    }

    void maskClear(Target &t, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
    {
        if (t.maskY1 <= t.maskY0)
            return;
        y0 = std::max(y0, t.maskY0);
        y1 = std::min(y1, t.maskY1);
        x1 = std::min<uint32_t>(x1, kTargetW);
        if (y1 <= y0 || x1 <= x0)
            return;
        const MaskRow m = maskRow(x0, x1);
        for (uint64_t *p = t.cpuMask.data() + y0 * kMaskWords, *end = t.cpuMask.data() + y1 * kMaskWords; p != end; p += kMaskWords)
        {
            p[0] &= ~m.w0;
            p[1] &= ~m.w1;
        }
        ++readGen;
    }

    void maskReset(Target &t)
    {
        if (t.maskY1 > t.maskY0)
        {
            std::fill(t.cpuMask.begin() + static_cast<std::ptrdiff_t>(t.maskY0) * kMaskWords,
                      t.cpuMask.begin() + static_cast<std::ptrdiff_t>(t.maskY1) * kMaskWords, 0ull);
            ++readGen;
        }
        t.maskY0 = t.maskY1 = 0u;
    }

    // Tira das pontas de [y0, y1) as linhas em que a VRAM ja vale na largura toda do alvo.
    void trimMaskedRows(const Target &t, uint32_t &y0, uint32_t &y1) const
    {
        if (t.maskY1 <= t.maskY0)
            return;
        const uint32_t w = std::min<uint32_t>(std::max<uint32_t>(t.fbw, 1u) * 64u, kTargetW);
        while (y0 < y1 && maskCovers(t, 0u, y0, w, y0 + 1u))
            ++y0;
        while (y1 > y0 && maskCovers(t, 0u, y1 - 1u, w, y1))
            --y1;
    }

    // Retangulos (pixels de t) que a area [x0, x1) x [y0, y1) de um buffer (bp, bw, psm) ocupa na memoria de t (pixel de
    // 32 bits). write: so blocos cobertos inteiros (ou, com pixel de 32 bits nos dois, linhas inteiras do bloco); senao
    // false. Leitura: o bloco tocado inteiro (ou as linhas exatas, com 32 bits). false tambem se nao sabe fazer a conta.
    bool footprintOn(const Target &t, uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, bool write,
                     std::vector<PixRect> &out, std::vector<uint32_t> *readyOut = nullptr) const
    {
        BlockGeom g;
        const int tl = layout32(t.psm);
        if (tl < 0 || t.fbw == 0u || t.fbw * 64u > static_cast<uint32_t>(kTargetW) || !blockGeom(psm, g) || (write && !writesWholeWords(psm)))
            return false;
        if (x1 <= x0 || y1 <= y0)
            return true;
        if (static_cast<uint64_t>((x1 - x0) / g.bw + 2u) * ((y1 - y0) / g.bh + 2u) > 65536u)
            return false; // grande demais para conferir bloco a bloco
        const uint8_t *tpos = tl == 0 ? kPosC32 : kPosZ32;
        const uint32_t ppr = std::max<uint32_t>(1u, std::max<uint32_t>(bw, 1u) * 64u / g.pw);
        const uint32_t tBase = t.fbp * 32u;
        const uint32_t sbw = log2u(g.bw), sbh = log2u(g.bh), spw = log2u(g.pw), sph = log2u(g.ph);
        const uint32_t fbwRcp = (65536u + t.fbw - 1u) / t.fbw; // tp / fbw exato para tp < 512 e fbw <= 16
        for (uint32_t cy0 = (y0 >> sbh) << sbh; cy0 < y1; cy0 += g.bh)
            for (uint32_t cx0 = (x0 >> sbw) << sbw; cx0 < x1; cx0 += g.bw)
            {
                const uint32_t blk = g.table[((cy0 & (g.ph - 1u)) >> sbh) * g.cols + ((cx0 & (g.pw - 1u)) >> sbw)];
                const uint32_t rel = (bp + ((cy0 >> sph) * ppr + (cx0 >> spw)) * 32u + blk - tBase) & 16383u;
                const uint32_t tp = rel >> 5, pos = tpos[rel & 31u];
                const uint32_t tq = (tp * fbwRcp) >> 16;
                const uint32_t rx = (tp - tq * t.fbw) * 64u + (pos & 7u) * 8u, ry = tq * 32u + (pos >> 3) * 8u;
                if (ry >= static_cast<uint32_t>(kTargetH))
                    continue; // fora do alvo
                const uint32_t sx0 = std::max(cx0, x0), sy0 = std::max(cy0, y0);
                const uint32_t sx1 = std::min(cx0 + g.bw, x1), sy1 = std::min(cy0 + g.bh, y1);
                const bool full = sx0 == cx0 && sy0 == cy0 && sx1 == cx0 + g.bw && sy1 == cy0 + g.bh;
                PixRect r;
                if (full || !g.word32)
                {
                    if (write && !full)
                        return false;
                    r = {rx, ry, rx + 8u, ry + 8u};
                }
                else
                {
                    // pixel de 32 bits nos dois: a mesma posicao dentro do bloco de 8x8
                    if (write && (sx0 != cx0 || sx1 != cx0 + g.bw))
                        return false;
                    r = {rx, ry + (sy0 - cy0), rx + 8u, ry + (sy1 - cy0)};
                }
                // emenda no anterior quando continua a mesma faixa (o mergeRects faria o mesmo, ordenando mais itens)
                if (!out.empty())
                {
                    PixRect &prev = out.back();
                    if (prev.y0 == r.y0 && prev.y1 == r.y1 && prev.x1 == r.x0 && (!readyOut || readyOut->back() == sy1))
                    {
                        prev.x1 = r.x1;
                        continue;
                    }
                }
                out.push_back(r);
                if (readyOut)
                    readyOut->push_back(sy1); // chega inteiro quando a transferencia passa da linha sy1 - 1
            }
        return true;
    }

    // O retangulo [x0, x0 + w) x [y0, y0 + h) de t (pixels da GS) a partir da textura do scatter (scatColor ou scatDepth,
    // com o canto do retangulo em 0, 0; ja ligada na unidade 0): os texels com bit no scatMask, ou todos (noMask).
    void scatterDraw(Target &t, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, bool noMask)
    {
        glDirty = true;
        glUseProgram(scatProgram);
        glBindVertexArray(emptyVao);
        glUniform2i(usOrg, static_cast<GLint>(x0), static_cast<GLint>(y0));
        glUniform1i(usDepth, t.depth ? 1 : 0);
        glUniform1i(usNoMask, noMask ? 1 : 0);
        glBindFramebuffer(GL_FRAMEBUFFER, t.depth ? fboFor(0, t.tex) : fboFor(t.tex, 0));
        glViewport(0, 0, kTargetW * S, kTargetH * S);
        glEnable(GL_SCISSOR_TEST);
        glScissor(static_cast<GLint>(x0) * S, static_cast<GLint>(y0) * S, static_cast<GLsizei>(w) * S, static_cast<GLsizei>(h) * S);
        glDisable(GL_BLEND);
        if (t.depth)
        {
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(GL_ALWAYS);
            glDepthMask(1);
            glColorMask(0, 0, 0, 0);
        }
        else
        {
            glDisable(GL_DEPTH_TEST);
            glDepthMask(0);
            glColorMask(1, 1, 1, 1);
        }
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(vao);
        glUseProgram(program);
    }

    // Os retangulos de t.cpuRects num desenho so (ver kScatterFragmentShader).
    void scatterCpuRects(Target &t)
    {
        gpuCat(GC_SCATTER);
        uint32_t bx0 = kTargetW, by0 = kTargetH, bx1 = 0u, by1 = 0u;
        for (const PixRect &r : t.cpuRects)
        {
            const uint32_t x1 = std::min<uint32_t>(r.x1, kTargetW), y1 = std::min<uint32_t>(r.y1, kTargetH);
            if (x1 <= r.x0 || y1 <= r.y0)
                continue;
            bx0 = std::min(bx0, r.x0 & ~7u);
            by0 = std::min(by0, r.y0);
            bx1 = std::max(bx1, x1);
            by1 = std::max(by1, y1);
        }
        if (bx1 <= bx0 || by1 <= by0)
            return;
        const uint32_t w = bx1 - bx0, h = by1 - by0, mw = (w + 7u) / 8u;
        scatMaskBuf.assign(static_cast<size_t>(mw) * h, 0u);
        for (const PixRect &r : t.cpuRects)
        {
            const uint32_t x1 = std::min<uint32_t>(r.x1, kTargetW), y1 = std::min<uint32_t>(r.y1, kTargetH);
            if (x1 <= r.x0 || y1 <= r.y0)
                continue;
            const uint32_t u0 = (r.x0 - bx0) / 8u, u1 = (x1 - bx0 + 7u) / 8u;
            for (uint32_t y = r.y0; y < y1; ++y)
                std::fill(scatMaskBuf.begin() + static_cast<std::ptrdiff_t>((y - by0) * mw + u0),
                          scatMaskBuf.begin() + static_cast<std::ptrdiff_t>((y - by0) * mw + u1), static_cast<uint8_t>(255u));
        }
        // a mesma leitura e conversao do uploadRect, no retangulo todo
        scratch.resize(static_cast<size_t>(w) * h);
        const uint32_t rpsm = (precise && !t.depth && t.psm == GS_PSM_Z24) ? GS_PSM_Z32 : t.psm;
        mem.ReadVramRect(rpsm, t.fbp * 32u, std::max<uint32_t>(t.fbw, 1u), bx0, by0, w, h, scratch.data());
        glDirty = true;
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, scatMask);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(mw), static_cast<GLsizei>(h), GL_RED, GL_UNSIGNED_BYTE, scatMaskBuf.data());
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glActiveTexture(GL_TEXTURE0);
        if (t.depth)
        {
            const float isc = static_cast<float>(1.0 / zScale(t.psm));
            scatZ.resize(scratch.size());
            for (size_t i = 0; i < scatZ.size(); ++i)
                scatZ[i] = static_cast<float>(scratch[i]) * isc;
            glBindTexture(GL_TEXTURE_2D, scatDepth);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_RED, GL_FLOAT, scatZ.data());
        }
        else
        {
            if (is16(t.psm))
                for (uint32_t &c : scratch)
                {
                    const uint32_t r = c & 31u, g = (c >> 5) & 31u, b = (c >> 10) & 31u;
                    c = ((r << 3) | (r >> 2)) | (((g << 3) | (g >> 2)) << 8) | (((b << 3) | (b >> 2)) << 16) | ((c & 0x8000u) ? 0x80000000u : 0u);
                }
            glBindTexture(GL_TEXTURE_2D, scatColor);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_RGBA, GL_UNSIGNED_BYTE, scratch.data());
        }
        scatterDraw(t, bx0, by0, w, h, false);
        ++gst.scatters;
        gst.scatterRects += t.cpuRects.size();
        ++gst.uploads;
        gst.uploadBytes += static_cast<uint64_t>(w) * h * 4u;
    }

    void uploadCpuRects(Target &t)
    {
        if (t.cpuRects.empty())
            return;
        flushBatch();
        mergeRects(t.cpuRects);
        // PS2_GL_SCATTER=0: um glTexSubImage2D por retangulo, como antes
        static const bool s_scatter = [] { const char *e = std::getenv("PS2_GL_SCATTER"); return !(e && e[0] == '0'); }();
        if (s_scatter && scatProgram && t.cpuRects.size() >= 8u)
        {
            scatterCpuRects(t);
            t.cpuRects.clear();
            t.cpuRectsSerial = 0u;
            return;
        }
        for (const PixRect &r : t.cpuRects)
        {
            const uint32_t x1 = std::min<uint32_t>(r.x1, kTargetW), y1 = std::min<uint32_t>(r.y1, kTargetH);
            if (x1 > r.x0 && y1 > r.y0)
                uploadRect(t, r.x0, r.y0, x1 - r.x0, y1 - r.y0);
        }
        t.cpuRects.clear();
        t.cpuRectsSerial = 0u;
    }

    // A CPU vai ler (bp, bw, psm, retangulo): precisa de algo que so a GPU tem em t?
    bool readNeedsGpu(const Target &t, uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
    {
        static const bool s_fast = [] { const char *e = std::getenv("PS2_GL_READFAST"); return !(e && e[0] == '0'); }();
        static const bool s_check = [] { const char *e = std::getenv("PS2_GL_READCHECK"); return e && e[0] == '1'; }();
        if (s_check)
        {
            const bool fast = readNeedsGpuFast(t, bp, bw, psm, x0, y0, x1, y1);
            const bool slow = readNeedsGpuSlow(t, bp, bw, psm, x0, y0, x1, y1);
            static uint64_t s_n = 0, s_bad = 0;
            ++s_n;
            if (fast != slow && ++s_bad <= 20u)
                std::fprintf(stderr, "[GL readcheck] diferente: rapido=%d lento=%d alvo fbp=%u fbw=%u psm=%x le bp=%u bw=%u psm=%x %u,%u-%u,%u\n", fast, slow,
                             t.fbp, t.fbw, t.psm, bp, bw, psm, x0, y0, x1, y1);
            if ((s_n & 0xFFFFu) == 0u)
                std::fprintf(stderr, "[GL readcheck] %llu conferidas, %llu diferentes\n", static_cast<unsigned long long>(s_n), static_cast<unsigned long long>(s_bad));
            return slow;
        }
        return s_fast ? readNeedsGpuFast(t, bp, bw, psm, x0, y0, x1, y1) : readNeedsGpuSlow(t, bp, bw, psm, x0, y0, x1, y1);
    }
    bool readNeedsGpuFast(const Target &t, uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
    {
        {
            // Mesmo percurso do footprintOn (leitura), sem montar a lista e parando no primeiro bloco que so a GPU tem.
            BlockGeom g;
            const int tl = layout32(t.psm);
            if (tl < 0 || t.fbw == 0u || t.fbw * 64u > static_cast<uint32_t>(kTargetW) || !blockGeom(psm, g))
                return true;
            if (x1 <= x0 || y1 <= y0)
                return false;
            if (static_cast<uint64_t>((x1 - x0) / g.bw + 2u) * ((y1 - y0) / g.bh + 2u) > 65536u)
                return true;
            const uint8_t *tpos = tl == 0 ? kPosC32 : kPosZ32;
            const uint32_t ppr = std::max<uint32_t>(1u, std::max<uint32_t>(bw, 1u) * 64u / g.pw);
            const uint32_t tBase = t.fbp * 32u;
            const uint32_t dy0 = t.dirtyY0, dy1 = std::min<uint32_t>(t.dirtyY1, kTargetH);
            const uint32_t sbw = log2u(g.bw), sbh = log2u(g.bh), spw = log2u(g.pw), sph = log2u(g.ph);
            const uint32_t fbwRcp = (65536u + t.fbw - 1u) / t.fbw;
            for (uint32_t cy0 = (y0 >> sbh) << sbh; cy0 < y1; cy0 += g.bh)
                for (uint32_t cx0 = (x0 >> sbw) << sbw; cx0 < x1; cx0 += g.bw)
                {
                    const uint32_t blk = g.table[((cy0 & (g.ph - 1u)) >> sbh) * g.cols + ((cx0 & (g.pw - 1u)) >> sbw)];
                    const uint32_t rel = (bp + ((cy0 >> sph) * ppr + (cx0 >> spw)) * 32u + blk - tBase) & 16383u;
                    const uint32_t tp = rel >> 5, pos = tpos[rel & 31u];
                    const uint32_t tq = (tp * fbwRcp) >> 16;
                    const uint32_t rx = (tp - tq * t.fbw) * 64u + (pos & 7u) * 8u, ry = tq * 32u + (pos >> 3) * 8u;
                    if (ry >= static_cast<uint32_t>(kTargetH))
                        continue;
                    uint32_t ry0 = ry, ry1 = ry + 8u;
                    if (g.word32)
                    {
                        const uint32_t sy0 = std::max(cy0, y0), sy1 = std::min(cy0 + g.bh, y1);
                        const bool full = sy0 == cy0 && sy1 == cy0 + g.bh && std::max(cx0, x0) == cx0 && std::min(cx0 + g.bw, x1) == cx0 + g.bw;
                        if (!full)
                        {
                            ry0 = ry + (sy0 - cy0);
                            ry1 = ry + (sy1 - cy0);
                        }
                    }
                    const uint32_t a0 = std::max(ry0, dy0), a1 = std::min(ry1, dy1);
                    if (a1 > a0 && !maskCovers(t, rx, a0, rx + 8u, a1))
                        return true;
                }
            return false;
        }
    }
    bool readNeedsGpuSlow(const Target &t, uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
    {
        footRects.clear();
        if (!footprintOn(t, bp, bw, psm, x0, y0, x1, y1, false, footRects))
            return true;
        const uint32_t dy0 = t.dirtyY0, dy1 = std::min<uint32_t>(t.dirtyY1, kTargetH);
        for (const PixRect &r : footRects)
        {
            const uint32_t ry0 = std::max(r.y0, dy0), ry1 = std::min(r.y1, dy1);
            if (ry1 > ry0 && !maskCovers(t, r.x0, ry0, r.x1, ry1))
                return true;
        }
        return false;
    }

    // syncToVram de uma leitura da CPU, olhando bloco a bloco o que ela le.
    void syncReadToVram(const PageSpan &span, uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
    {
        if (!precise)
        {
            syncToVram(span);
            return;
        }
        for (auto &kv : targets)
        {
            Target &t = kv.second;
            // textura no byte alto em cima de um alvo de 32 bits em que a GPU nao escreveu esse byte (Z24, CT24 ou FBMSK
            // no alfa): a VRAM ja tem tudo. O UN5 guarda as texturas de efeito no byte alto do Z24 do fbp 240 e do fb112.
            if (highByteOnly(psm) && layout32(t.psm) >= 0 && !t.wroteHigh)
                continue;
            if (t.gpuDirty && pageSpanRows(t.fbp, t.fbw, t.psm, t.dirtyY0, t.dirtyY1).overlaps(span) && readNeedsGpu(t, bp, bw, psm, x0, y0, x1, y1))
                download(t);
        }
    }

    // Transferencia host -> VRAM: um alvo com desenho da GPU embaixo nao desce se ela reescreve blocos inteiros dele;
    // esses blocos sobem da VRAM antes do proximo uso do alvo e valem para leituras da CPU. O UN5 usa a area dos efeitos
    // da luta (fbp 448-511) para sombra/bloom e, no mesmo quadro, para CLUTs e texturas de 4/8 bits: cada transferencia
    // descia o alvo inteiro (~4 esperas pela GPU por quadro).
    void syncTransferDst(const GSTransferCommand &c, const PageSpan &dst)
    {
        const GSBitBltBuf &bb = c.bitbltbuf;
        const uint32_t x0 = c.trxpos.dsax, y0 = c.trxpos.dsay;
        for (auto &kv : targets)
        {
            Target &t = kv.second;
            if (precise && highByteOnly(bb.dpsm) && t.depth && t.psm == GS_PSM_Z24)
            {
                t.xferSerial = xferSerial; // so o byte alto, que o alvo de Z24 nao tem: nada a descer nem a subir
                continue;
            }
            if (!t.gpuDirty || !dirtySpanOf(t).overlaps(dst))
                continue;
            footRects.clear();
            footReady.clear();
            if (precise && footprintOn(t, bb.dbp, bb.dbw, bb.dpsm, x0, y0, x0 + c.trxreg.rrw, y0 + c.trxreg.rrh, true, footRects, &footReady))
            {
                // em ordem de chegada; os blocos que chegam na mesma linha juntos
                XferPrecise e{};
                if (!xferSpare.empty())
                {
                    e = std::move(xferSpare.back());
                    xferSpare.pop_back();
                    e.rects.clear();
                    e.ready.clear();
                }
                e.key = kv.first;
                e.fbw = t.fbw;
                e.psm = t.psm;
                e.next = 0;
                // o footprintOn anda linha a linha de blocos, entao quase sempre ja vem em ordem de chegada
                const bool inOrder = std::is_sorted(footReady.begin(), footReady.end());
                if (!inOrder)
                {
                    xferOrder.resize(footRects.size());
                    for (size_t i = 0; i < xferOrder.size(); ++i)
                        xferOrder[i] = i;
                    std::stable_sort(xferOrder.begin(), xferOrder.end(), [&](size_t a, size_t b) { return footReady[a] < footReady[b]; });
                }
                const auto at = [&](size_t i) { return inOrder ? i : xferOrder[i]; };
                std::vector<PixRect> &group = xferGroup;
                for (size_t i = 0; i < footRects.size();)
                {
                    const uint32_t ready = footReady[at(i)];
                    group.clear();
                    for (; i < footRects.size() && footReady[at(i)] == ready; ++i)
                        group.push_back(footRects[at(i)]);
                    mergeRects(group);
                    for (const PixRect &r : group)
                    {
                        e.rects.push_back(r);
                        e.ready.push_back(ready);
                    }
                }
                t.xferSerial = xferSerial;
                xferPrecise.push_back(std::move(e));
            }
            else
                download(t);
        }
    }

    // A transferencia chegou na VRAM ate a linha doneY (y da transferencia, exclusivo): os blocos novos dela nos alvos
    // tratados por blocos sobem antes do proximo uso (cada um uma vez) e passam a valer na VRAM.
    void applyPreciseXfer(uint32_t doneY)
    {
        for (XferPrecise &e : xferPrecise)
        {
            if (e.next >= e.rects.size() || e.ready[e.next] > doneY)
                continue;
            auto it = targets.find(e.key);
            if (it == targets.end() || it->second.fbw != e.fbw || it->second.psm != e.psm)
            {
                e.next = e.rects.size();
                continue;
            }
            Target &t = it->second;
            const uint32_t lim = std::min<uint32_t>(std::max(t.rows, t.uploadedRows), kTargetH);
            for (; e.next < e.rects.size() && e.ready[e.next] <= doneY; ++e.next)
            {
                PixRect r = e.rects[e.next];
                r.y1 = std::min(r.y1, lim);
                r.x1 = std::min<uint32_t>(r.x1, kTargetW);
                if (r.y1 <= r.y0 || r.x1 <= r.x0)
                    continue;
                t.cpuRects.push_back(r);
                maskSet(t, r.x0, r.y0, r.x1, r.y1);
            }
        }
    }

    // Paginas das linhas [y0, y1) da transferencia em curso (como o pageSpan dela: bloco inicial fora do comeco da
    // pagina e colunas alem da largura do buffer pegam paginas a mais).
    PageSpan xferRowsSpan(uint32_t y0, uint32_t y1)
    {
        const GSBitBltBuf &bb = xferCmd.bitbltbuf;
        PageSpan sp = pageSpanRows(bb.dbp >> 5, bb.dbw, bb.dpsm, y0, y1);
        if (sp.last <= sp.first)
            return sp;
        const PsmGeom g = psmGeom(bb.dpsm);
        const uint32_t bufCols = std::max<uint32_t>(bb.dbw, 1u) * 64u;
        const uint32_t cols = xferCmd.trxpos.dsax + xferCmd.trxreg.rrw;
        if (cols > bufCols)
            sp.last += (cols - bufCols + g.pw - 1u) / g.pw;
        if ((bb.dbp & 31u) != 0u)
            ++sp.last;
        return sp;
    }

    // Um pedaco de sizeBytes da transferencia chegou (o GSCpuBackend ja escreveu na VRAM).
    void xferChunk(uint32_t sizeBytes)
    {
        gpuCat(GC_XFER);
        const uint32_t rrw = xferCmd.trxreg.rrw, rrh = xferCmd.trxreg.rrh;
        if (rrw == 0u || rrh == 0u)
            return;
        // pixels deste pedaco, como o UploadImage do GSCpuBackend conta (24 bits: a sobra de bytes do pedaco fica fora)
        uint64_t pix = 0;
        switch (xferCmd.bitbltbuf.dpsm)
        {
        case GS_PSM_CT24:
        case GS_PSM_Z24:
            pix = sizeBytes / 3u;
            break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            pix = sizeBytes / 2u;
            break;
        case GS_PSM_T8:
        case GS_PSM_T8H:
            pix = sizeBytes;
            break;
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            pix = static_cast<uint64_t>(sizeBytes) * 2u;
            break;
        default:
            pix = sizeBytes / 4u;
            break;
        }
        const uint64_t total = static_cast<uint64_t>(rrw) * rrh;
        xferPixels = std::min(total, xferPixels + pix);
        const uint32_t full = static_cast<uint32_t>(xferPixels / rrw);
        const uint32_t touched = static_cast<uint32_t>((xferPixels + rrw - 1u) / rrw);
        const uint32_t dsay = xferCmd.trxpos.dsay;
        ++gst.xferChunks;
        applyPreciseXfer(dsay + full);
        // a linha incompleta do pedaco anterior pode ter recebido mais pixels: entra de novo
        if (touched > xferRowsFull)
            invalidateFromVram(xferRowsSpan(dsay + xferRowsFull, dsay + touched));
        xferRowsFull = full;
    }

    // CLD: a GS le a CLUT da VRAM (8x2 ou 16x16 em CSM1, uma linha em CSM2).
    void syncClutToVram(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
    {
        const bool fourBit = tex0.psm == GS_PSM_T4 || tex0.psm == GS_PSM_T4HL || tex0.psm == GS_PSM_T4HH;
        uint32_t bw = 1u, x0 = 0u, y0 = 0u, x1 = fourBit ? 8u : 16u, y1 = fourBit ? 2u : 16u;
        if (tex0.csm != 0u)
        {
            bw = texclut.cbw != 0u ? static_cast<uint32_t>(texclut.cbw) : 1u;
            x0 = static_cast<uint32_t>(texclut.cou) * 16u;
            y0 = static_cast<uint32_t>(texclut.cov);
            x1 = x0 + (fourBit ? 16u : 256u);
            y1 = y0 + 1u;
        }
        syncWhy = "clut";
        syncReadToVram(pageSpan(tex0.cbp >> 5, bw, tex0.cpsm, y1, x1, (tex0.cbp & 31u) != 0u), tex0.cbp, bw, tex0.cpsm, x0, y0, x1, y1);
        syncWhy = "?";
    }

    // Passa o desenho que so a GPU tem em src (linhas sujas) para dst, outra vista de 32 bits da mesma memoria: cor com
    // outro FBW/ordem de blocos, cor -> Z24 ou Z24 -> cor. dst sobe da VRAM antes nas linhas tocadas e depois fica sujo,
    // com o desenho de src. false: nao sabe (o chamador desce src para a VRAM).
    bool copyView(Target &src, Target &dst, uint32_t dstRows)
    {
        gpuCat(GC_VIEW);
        if (!precise || !viewProgram || layout32(src.psm) < 0 || layout32(dst.psm) < 0 || src.fbw == 0u || dst.fbw == 0u ||
            src.fbw * 64u > static_cast<uint32_t>(kTargetW) || dst.fbw * 64u > static_cast<uint32_t>(kTargetW))
            return false;
        int mode = 0;
        if (dst.depth)
        {
            if (src.depth || dst.psm != GS_PSM_Z24)
                return false;
            mode = 1;
        }
        else if (src.depth)
        {
            if (src.psm != GS_PSM_Z24)
                return false;
            mode = 2;
        }
        uint32_t sy0 = src.dirtyY0, sy1 = std::min<uint32_t>(src.dirtyY1, kTargetH);
        trimMaskedRows(src, sy0, sy1);
        if (!src.gpuDirty || sy1 <= sy0)
            return true; // a VRAM ja tem tudo
        uint32_t y0, y1;
        if (!rowsInSpan(dst, pageSpanRows(src.fbp, src.fbw, src.psm, sy0, sy1), y0, y1))
            return true;
        uploadCpuRects(src);
        uploadCpuRects(dst);
        materialize(dst, std::max(dstRows, y1));
        flushBatch();
        glDirty = true;
        ++gst.views;
        glUseProgram(viewProgram);
        glBindVertexArray(emptyVao);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, src.tex);
        glUniform4i(uvDstG, static_cast<GLint>(dst.fbp * 32u), static_cast<GLint>(dst.fbw), layout32(dst.psm), mode);
        glUniform3i(uvSrcG, static_cast<GLint>(src.fbp * 32u), static_cast<GLint>(src.fbw), layout32(src.psm));
        glUniform2i(uvSrcRows, static_cast<GLint>(sy0), static_cast<GLint>(sy1));
        glBindFramebuffer(GL_FRAMEBUFFER, mode == 1 ? fboFor(0, dst.tex) : fboFor(dst.tex, 0));
        glViewport(0, 0, kTargetW * S, kTargetH * S);
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, static_cast<GLint>(y0) * S, static_cast<GLsizei>(dst.fbw * 64u) * S, static_cast<GLsizei>(y1 - y0) * S);
        glDisable(GL_BLEND);
        if (mode == 1)
        {
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(GL_ALWAYS);
            glDepthMask(1);
            glColorMask(0, 0, 0, 0);
        }
        else
        {
            glDisable(GL_DEPTH_TEST);
            glDepthMask(0);
            glColorMask(1, 1, 1, mode == 2 ? 0 : 1); // Z24 nao tem o byte alto: o da VRAM fica
        }
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(vao);
        glUseProgram(program);
        if (!dst.gpuDirty || dst.dirtyY1 <= dst.dirtyY0)
        {
            dst.dirtyY0 = y0;
            dst.dirtyY1 = y1;
        }
        else
        {
            dst.dirtyY0 = std::min(dst.dirtyY0, y0);
            dst.dirtyY1 = std::max(dst.dirtyY1, y1);
        }
        dst.gpuDirty = true;
        dst.rows = std::max(dst.rows, y1);
        dst.drawSeq = std::max(dst.drawSeq, src.drawSeq);
        if (mode == 0 && src.wroteHigh)
            dst.wroteHigh = true;
        maskClear(dst, 0u, y0, kTargetW, y1);
        ++aliasEpoch;
        ++readGen;
        return true;
    }

    // Troca de formato/largura num endereco: o desenho do alvo velho vai para o novo pela GPU, se o novo cobre todas as
    // paginas sujas do velho.
    bool remapView(Target &old, Target &fresh)
    {
        if (!precise || old.depth || fresh.depth)
            return false;
        uint32_t sy0 = old.dirtyY0, sy1 = std::min<uint32_t>(old.dirtyY1, kTargetH);
        trimMaskedRows(old, sy0, sy1);
        if (!old.gpuDirty || sy1 <= sy0)
            return true; // a VRAM ja tem tudo
        if (layout32(old.psm) < 0 || layout32(fresh.psm) < 0 || fresh.fbw == 0u)
            return false;
        const PageSpan sp = pageSpanRows(old.fbp, old.fbw, old.psm, sy0, sy1);
        const PageSpan all = pageSpanRows(fresh.fbp, fresh.fbw, fresh.psm, 0u, kTargetH);
        if (sp.first < all.first || sp.last > all.last)
            return false;
        return copyView(old, fresh, 0u);
    }

    // ------------------------------------------------------------ texturas
    struct TexBind
    {
        GLuint tex = 0;
        int ox = 0, oy = 0, texaMode = 0, depth = 0;
        bool scaled = false; // alvo: na resolucao interna (S x S texels por texel da GS)
        int scale = 0;       // texels por texel da GS quando nao e S (print em alta do UN5: 2S)
        bool fromTarget = false; // alvo de cor lido como textura
        bool native = false;     // ... com conteudo nativo (nativeLook)
    };

    // Linhas de textura [v0, v1) que a primitiva le (caixa das coordenadas, com margem para o bilinear).
    static void texelRows(const GSPrimitiveBatch &b, uint32_t texH, uint32_t &v0, uint32_t &v1, uint32_t &v1Exact)
    {
        const GSDrawState &st = b.state;
        float lo = 1e30f, hi = -1e30f;
        for (uint32_t i = 0; i < b.vertexCount && i < 3u; ++i)
        {
            const GSVertex &v = b.vertices[i];
            float t;
            if (st.prim.fst)
                t = static_cast<float>(v.v) / 16.0f;
            else
            {
                const float q = std::fabs(v.q) > 1e-8f ? v.q : 1.0f;
                t = v.t / q * static_cast<float>(texH);
            }
            lo = std::min(lo, t);
            hi = std::max(hi, t);
        }
        v0 = 0u;
        v1 = v1Exact = texH;
        if (!(lo <= hi) || lo < -1e6f || hi > 1e6f)
            return;
        v1Exact = static_cast<uint32_t>(std::clamp(static_cast<int>(std::floor(hi)), 0, static_cast<int>(texH)));
        // A borda final e exclusiva (o ultimo centro de pixel fica dentro); o bilinear so encosta na linha seguinte
        // quando a coordenada tem fracao. A copia fb0 -> fb112 vai ate v=448 exato: a linha 448 ja e o fb112.
        const int extra = (st.linearFilter && hi != std::floor(hi)) ? 1 : 0;
        v0 = static_cast<uint32_t>(std::clamp(static_cast<int>(std::floor(lo)) - (st.linearFilter ? 1 : 0), 0, static_cast<int>(texH)));
        v1 = static_cast<uint32_t>(std::clamp(static_cast<int>(std::ceil(hi)) + extra, static_cast<int>(v0), static_cast<int>(texH)));
    }

    bool targetAsTexture(const GSPrimitiveBatch &batch, const Target *drawTarget, const Target *drawDepth, TexBind &out)
    {
        const GSDrawState &st = batch.state;
        const GSTex0Reg &tx = st.context.tex0;
        const uint32_t psm = tx.psm;
        if (precise && psm == GS_PSM_Z24 && (tx.tbp0 & 31u) == 0u)
        {
            // Z da cena lido como textura Z24 (a sombra do UN5 copia o Z do fbp 240 para o fbp 480): o shader tira os
            // bytes do alvo de Z na GPU. Antes o Z descia inteiro para a CPU a cada quadro.
            const auto zit = targets.find((static_cast<uint64_t>(tx.tbp0 >> 5) << 1) | 1u);
            if (zit == targets.end() || zit->second.psm != GS_PSM_Z24 || zit->second.fbw != tx.tbw || &zit->second == drawDepth)
                return false;
            Target &t = zit->second;
            uint32_t v0, v1, v1Exact;
            texelRows(batch, 1u << std::min<uint32_t>(tx.th, 10u), v0, v1, v1Exact);
            prepare(t, std::max<uint32_t>(v1, 1u));
            out.tex = t.tex;
            out.ox = out.oy = 0;
            out.texaMode = 1;
            out.depth = 1;
            out.scaled = true;
            return true;
        }
        if (!(psm == GS_PSM_CT32 || psm == GS_PSM_CT24 || is16(psm)) || isZ(psm) || (tx.tbp0 & 31u) != 0u)
            return false;
        const uint32_t page = tx.tbp0 >> 5;
        const uint32_t texH = 1u << std::min<uint32_t>(tx.th, 10u);
        // O alvo que comeca na pagina da textura e o dono dela e vem antes dos que a cobrem com deslocamento. O fb0 do
        // UN5 tem 448 linhas, mas o bloom da luta volta para ele com scissor ate 511 (rows = 512): no laco abaixo ele
        // vinha primeiro e casava com a textura no fb112 a partir da linha 448, e o blur de 0x10a6b0 (que le o fb112)
        // amostrava linhas velhas do alvo do fb0 em vez da imagem que esta no fb112.
        const auto exact = targets.find(static_cast<uint64_t>(page) << 1);
        Target *const exactTarget = exact != targets.end() ? &exact->second : nullptr;
        // 1a passada: alvos com desenho que a VRAM nao tem. 2a: alvos limpos (iguais a VRAM), se nenhum alvo sujo
        // cobre as linhas que a primitiva le. Antes um alvo limpo (o fb0 depois do present) ia para a CPU: a copia
        // fb0 -> fb112 do UN5 (em faixas, textura de 1024x512) decodificava o fb0 e descia o fb112 a cada faixa.
        for (int round = 0; round < 3; ++round)
        for (auto &kv : targets)
        {
            Target &t = kv.second;
            // round 0: so o alvo exato (sujo ou limpo); 1 e 2: as duas passadas com os outros
            const bool isExact = &t == exactTarget;
            if (isExact != (round == 0))
                continue;
            const int pass = round == 0 ? (t.gpuDirty ? 0 : 1) : round - 1;
            if (t.depth || t.gpuDirty != (pass == 0) || t.fbw != tx.tbw || is16(t.psm) != is16(psm) || page < t.fbp)
                continue;
            const PsmGeom g = psmGeom(t.psm);
            const uint32_t ppr = std::max<uint32_t>(1u, t.fbw * 64u / g.pw);
            if ((page - t.fbp) % ppr != 0u)
                continue;
            const uint32_t oy = (page - t.fbp) / ppr * g.ph;
            if (oy >= t.rows)
                continue;
            uint32_t needRows = std::min<uint32_t>(oy + texH, kTargetH);
            if (pass == 1)
            {
                uint32_t v0, v1, v1Exact;
                texelRows(batch, texH, v0, v1, v1Exact);
                // a linha fracionaria do fim (bilinear) nao conta: a copia fb0 -> fb112 do UN5 le ate v=448.5 e a
                // linha 448 ja e o fb112 que ela mesma esta desenhando (no hardware entra um pouco dele na ultima linha)
                const PageSpan used = pageSpanRows(t.fbp, t.fbw, t.psm, oy + v0, std::min<uint32_t>(oy + std::max(v0 + 1u, v1Exact), kTargetH));
                bool covered = false;
                for (auto &ov : targets)
                    if (&ov.second != &t && ov.second.gpuDirty && dirtySpanOf(ov.second).overlaps(used))
                        covered = true;
                if (covered)
                    continue;
                needRows = std::min<uint32_t>(oy + v1, kTargetH);
            }
            prepare(t, needRows);
            GLuint tex = t.tex;
            if (drawTarget == &t)
            {
                // le e escreve o mesmo alvo: copia antes (o OpenGL nao define o resultado). So as linhas que a
                // primitiva pode ler (na resolucao interna o alvo inteiro e grande).
                flushBatch();
                glDirty = true;
                ++gst.blits;
                if (!copyTex || copyW < t.texW)
                {
                    if (copyTex)
                    {
                        for (auto f = fbos.begin(); f != fbos.end();)
                        {
                            if ((f->first >> 32) == copyTex)
                            {
                                glDeleteFramebuffers(1, &f->second);
                                f = fbos.erase(f);
                            }
                            else
                                ++f;
                        }
                        glDeleteTextures(1, &copyTex);
                    }
                    copyW = std::max(copyW, t.texW);
                    glGenTextures(1, &copyTex);
                    glBindTexture(GL_TEXTURE_2D, copyTex);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(copyW) * S, kTargetH * S, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                }
                const GLint cw = static_cast<GLint>(t.texW) * S, ch = static_cast<GLint>(std::max(needRows, 1u)) * S;
                glBindFramebuffer(GL_READ_FRAMEBUFFER, fboFor(t.tex, 0));
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fboFor(copyTex, 0));
                glDisable(GL_SCISSOR_TEST);
                glBlitFramebuffer(0, 0, cw, ch, 0, 0, cw, ch, GL_COLOR_BUFFER_BIT, GL_NEAREST);
                tex = copyTex;
            }
            out.tex = tex;
            out.ox = 0;
            out.oy = static_cast<int>(oy);
            out.texaMode = psm == GS_PSM_CT24 ? 1 : (is16(psm) ? 2 : 0);
            out.scaled = true;
            out.fromTarget = true;
            out.native = t.nativeLook;
            return true;
        }
        return false;
    }

    GLuint hiresTex = 0;
    bool hiresOn = false;
    uint32_t hiresTbp = 0, hiresW = 0, hiresH = 0;
    int hiresScale = 1;
    void un5HiresPoll()
    {
        int req;
        uint32_t tbp, w, h;
        {
            std::lock_guard<std::mutex> lock(g_un5HiresMutex);
            req = g_un5HiresReq;
            g_un5HiresReq = 0;
            tbp = g_un5HiresTbp;
            w = g_un5HiresW;
            h = g_un5HiresH;
        }
        if (!req || !ok)
            return;
        flushBatch();
        if (hiresTex)
        {
            for (auto f = fbos.begin(); f != fbos.end();)
            {
                if ((f->first >> 32) == hiresTex)
                {
                    glDeleteFramebuffers(1, &f->second);
                    f = fbos.erase(f);
                }
                else
                    ++f;
            }
            glDeleteTextures(1, &hiresTex);
            hiresTex = 0;
        }
        hiresOn = false;
        glDirty = true;
        gc.tex = ~0u;
        if (req != 1 || w == 0u || h == 0u)
            return;
        auto it = targets.find(0ull); // fb0 (cor)
        if (it == targets.end())
        {
            std::fprintf(stderr, "[GS gl] print em alta: fb0 sem alvo na GPU\n");
            return;
        }
        Target &t = it->second;
        prepare(t, 448u);
        // 2S: a textura de 256 texels cobre a tela de 512, entao a tela inteira na resolucao interna cabe nela
        hiresScale = 2 * S;
        const GLsizei dw = static_cast<GLsizei>(w) * hiresScale, dh = static_cast<GLsizei>(h) * hiresScale;
        glGenTextures(1, &hiresTex);
        glBindTexture(GL_TEXTURE_2D, hiresTex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, dw, dh, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        // a tela inteira na resolucao interna, lida direto do alvo (como a descida com S = 1; o glBlitFramebuffer daqui
        // saia preto)
        const GLsizei sw = 512 * S, sh = 448 * S;
        std::vector<uint8_t> src(static_cast<size_t>(sw) * sh * 4u);
        glBindFramebuffer(GL_FRAMEBUFFER, fboFor(t.tex, 0));
        glReadPixels(0, 0, sw, sh, GL_RGBA, GL_UNSIGNED_BYTE, src.data());
        // linha 0 do print = fim da tela (a copia do jogo vai de v 448 a 0); 448 linhas esticadas para as dh
        std::vector<uint8_t> px(static_cast<size_t>(dw) * dh * 4u);
        for (GLsizei y = 0; y < dh; ++y)
        {
            const GLsizei sy = sh - 1 - std::min<GLsizei>(sh - 1, static_cast<GLsizei>((static_cast<int64_t>(y) * sh) / dh));
            const uint8_t *row = src.data() + static_cast<size_t>(sy) * sw * 4u;
            uint8_t *o = px.data() + static_cast<size_t>(y) * dw * 4u;
            for (GLsizei x = 0; x < dw; ++x, o += 4)
            {
                const uint8_t *p = row + static_cast<size_t>((static_cast<int64_t>(x) * sw) / dw) * 4u;
                const uint32_t g = (p[0] * 0x4Du + p[1] * 0x97u + p[2] * 0x1Cu) >> 8;
                o[0] = o[1] = o[2] = static_cast<uint8_t>(g);
                o[3] = 0x80u;
            }
        }
        glBindTexture(GL_TEXTURE_2D, hiresTex);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, dw, dh, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        // [diag] PS2_STOREIMAGE_DUMP=1: a imagem montada (reduzida para 256x256) e o estado do alvo fb0
        static const bool s_dump = std::getenv("PS2_STOREIMAGE_DUMP") != nullptr;
        if (s_dump)
        {
            uint64_t sum = 0;
            for (size_t i = 0; i < px.size(); i += 4u)
                sum += px[i];
            std::fprintf(stderr, "[GS gl] print em alta: fb0 texW=%u rows=%u gpuDirty=%d stale=%d S=%d media=%.1f\n", t.texW,
                         t.rows, t.gpuDirty ? 1 : 0, t.stale ? 1 : 0, S, static_cast<double>(sum) / static_cast<double>(px.size() / 4u));
            if (FILE *f = std::fopen("ps2_debug_dumps/print_alta.ppm", "wb"))
            {
                std::fprintf(f, "P6\n%u %u\n255\n", w, h);
                for (uint32_t y = 0; y < h; ++y)
                    for (uint32_t x = 0; x < w; ++x)
                        std::fwrite(px.data() + (static_cast<size_t>(y) * hiresScale * dw + static_cast<size_t>(x) * hiresScale) * 4u, 1, 3, f);
                std::fclose(f);
            }
        }
        gc.tex = ~0u;
        glDirty = true;
        hiresOn = true;
        hiresTbp = tbp;
        hiresW = w;
        hiresH = h;
        std::fprintf(stderr, "[GS gl] print em alta: %dx%d (escala %d) no lugar da textura tbp=%u %ux%u\n", dw, dh, hiresScale, tbp,
                     w, h);
    }

    // Textura HD da entrada pronta na thread (gs_texreplace.cpp): sobe e fica no lugar da original.
    void pollReplacement(TexEntry &e)
    {
        ps2texrep::Ready r;
        const int state = ps2texrep::poll(e.replJob, r);
        if (state == 0)
            return;
        e.replJob = 0;
        if (state < 0 || r.px.empty())
            return;
        flushBatch(); // o lote pendente pode estar com a textura original
        GLuint t = 0;
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D, t);
        gc.tex = ~0u;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(r.w), static_cast<GLsizei>(r.h), 0, GL_RGBA, GL_UNSIGNED_BYTE, r.px.data());
        glDeleteTextures(1, &e.tex);
        texBytes -= e.bytes;
        e.bytes = r.px.size() * 4u;
        texBytes += e.bytes;
        e.tex = t;
        e.scale = r.scale;
        e.alo = 0;
        e.ahi = 255;
        lastTex.valid = false;
    }

    // Pacote de texturas HD ligado/desligado/relido: tudo decodificado de novo.
    void dropDecodedTextures()
    {
        flushBatch();
        for (auto &kv : texByContent)
        {
            glDeleteTextures(1, &kv.second.tex);
            ps2texrep::cancel(kv.second.replJob);
        }
        texByContent.clear();
        texBytes = 0;
        texFast.clear();
        lastTex.valid = false;
    }

    // Every pixel of the batch has the same opacity.
    bool evenAlpha() const
    {
        if (cur.tme && cur.tcc && curTexALo != curTexAHi)
            return false;
        for (const Vertex &v : verts)
            if (v.a != verts[0].a)
                return false;
        return true;
    }

    // Vertices of the strip (or fan) that begins at `from`: the next triangle belongs to it while it shares two corners.
    size_t stripLength(size_t from) const
    {
        const auto same = [](const Vertex &a, const Vertex &b) { return a.x == b.x && a.y == b.y && a.z == b.z; };
        size_t k = from + 3;
        for (; k + 3 <= verts.size(); k += 3)
            if (!same(verts[k + 1], verts[k - 1]) || !(same(verts[k], verts[k - 2]) || same(verts[k], verts[k - 3])))
                break;
        return std::min(k, verts.size()) - from;
    }

    // What the alpha test says of the whole pending batch: 1 all its pixels pass, -1 none does, 0 not known. PS2_GL_SETTLE=0:
    // never known. The range leaves 2 to spare on each side for the rounding of the interpolation.
    int settledAlphaTest() const
    {
        static const bool s_on = [] { const char *e = std::getenv("PS2_GL_SETTLE"); return !(e && e[0] == '0'); }();
        if (!s_on || verts.empty())
            return 0;
        const GlDrawState &s = cur;
        int lo = 255, hi = 0;
        if (!s.tme || !s.tcc || s.tfx == 0 || s.tfx == 2)
            for (const Vertex &v : verts)
            {
                lo = std::min<int>(lo, v.a);
                hi = std::max<int>(hi, v.a);
            }
        if (s.tme && s.tcc)
        {
            const int tl = curTexALo, th = curTexAHi;
            if (s.tfx == 0)
            {
                lo = lo * tl / 128;
                hi = hi * th / 128;
            }
            else if (s.tfx == 2)
            {
                lo += tl;
                hi += th;
            }
            else
            {
                lo = tl;
                hi = th;
            }
        }
        lo = std::max(std::min(lo, 255) - 2, 0);
        hi = std::min(hi + 2, 255);
        const int r = s.aref;
        switch (s.atst)
        {
        case 2: return hi < r ? 1 : (lo >= r ? -1 : 0);  // LESS
        case 3: return hi <= r ? 1 : (lo > r ? -1 : 0);  // LEQUAL
        case 4: return hi < r || lo > r ? -1 : 0;        // EQUAL
        case 5: return lo >= r ? 1 : (hi < r ? -1 : 0);  // GEQUAL
        case 6: return lo > r ? 1 : (hi <= r ? -1 : 0);  // GREATER
        case 7: return hi < r || lo > r ? 1 : 0;         // NOTEQUAL
        default: return 0;
        }
    }

    uint8_t texALo = 0, texAHi = 255;       // alpha range of the texture decodedTexture just returned
    uint8_t curTexALo = 0, curTexAHi = 255; // ... of the pending batch's

    GLuint decodedTexture(const GSDrawState &st, uint32_t w, uint32_t h, int &scale)
    {
        const GSTex0Reg &tx = st.context.tex0;
        static const bool s_texLast = [] { const char *e = std::getenv("PS2_GL_TEXLAST"); return !(e && e[0] == '0'); }();
        const uint32_t replGen = ps2TexReplaceSettings().gen.load(std::memory_order_relaxed);
        if (replGen != texReplGen)
        {
            texReplGen = replGen;
            dropDecodedTextures();
        }
        const bool indexedPsm = tx.psm == GS_PSM_T8 || tx.psm == GS_PSM_T4 || tx.psm == GS_PSM_T8H || tx.psm == GS_PSM_T4HL || tx.psm == GS_PSM_T4HH;
        const uint32_t texaKey = (static_cast<uint32_t>(st.texa.ta0) << 16) | (static_cast<uint32_t>(st.texa.ta1) << 8) | (st.texa.aem ? 1u : 0u);
        const uint32_t clutKey = indexedPsm ? ((static_cast<uint32_t>(tx.cpsm) << 16) | (static_cast<uint32_t>(tx.csm) << 8) | tx.csa) : 0u;
        // com texturas HD a regiao do CLAMP muda o nome no pacote (e o que vai na textura)
        const uint64_t replRegion = ps2texrep::active() ? ps2texrep::regionKey(st.context.clamp, tx.tw, tx.th) : 0u;
        if (s_texLast && lastTex.valid && lastTex.epoch == pageEpoch && lastTex.readGen == readGen && (!indexedPsm || lastTex.clutGen == clutGen) &&
            lastTex.tbp0 == tx.tbp0 && lastTex.tbw == tx.tbw && lastTex.psm == tx.psm && lastTex.w == w && lastTex.h == h && lastTex.texa == texaKey &&
            lastTex.clut == clutKey && lastTex.clamp == replRegion)
        {
            scale = lastTex.scale;
            texALo = lastTex.alo;
            texAHi = lastTex.ahi;
            return lastTex.tex;
        }
        bool pending = false;
        const GLuint t = decodedTextureSlow(st, w, h, replRegion, scale, pending);
        if (pending)
        {
            // HD ainda carregando: sem atalho, para a proxima primitiva ver quando ficar pronta
            lastTex.valid = false;
            return t;
        }
        lastTex.valid = true;
        lastTex.clamp = replRegion;
        lastTex.scale = scale;
        lastTex.epoch = pageEpoch;
        lastTex.readGen = readGen;
        lastTex.clutGen = clutGen;
        lastTex.tbp0 = tx.tbp0;
        lastTex.tbw = tx.tbw;
        lastTex.psm = tx.psm;
        lastTex.w = w;
        lastTex.h = h;
        lastTex.texa = texaKey;
        lastTex.clut = clutKey;
        lastTex.tex = t;
        lastTex.alo = texALo;
        lastTex.ahi = texAHi;
        return t;
    }

    GLuint decodedTextureSlow(const GSDrawState &st, uint32_t w, uint32_t h, uint64_t replRegion, int &scale, bool &pending)
    {
        scale = 1;
        pending = false;
        const GSTex0Reg &tx = st.context.tex0;
        const PsmGeom g = psmGeom(tx.psm);
        const PageSpan span = pageSpan(tx.tbp0 >> 5, tx.tbw, tx.psm, h, w, (tx.tbp0 & 31u) != 0u);
        if (syncLogOn())
        {
            std::snprintf(syncWhyBuf, sizeof(syncWhyBuf), "textura tbp=%u tbw=%u psm=0x%x %ux%u", static_cast<unsigned>(tx.tbp0),
                          static_cast<unsigned>(tx.tbw), static_cast<unsigned>(tx.psm), w, h);
            syncWhy = syncWhyBuf;
        }
        // textura em cima de algo que a GPU desenhou: desce primeiro, se le blocos que so a GPU tem
        const uint64_t rkey = hashMix(hashMix(hashMix(0x52ull, tx.tbp0), (static_cast<uint64_t>(tx.tbw) << 8) | tx.psm), (static_cast<uint64_t>(w) << 16) | h);
        auto rk = readOk.find(rkey);
        if (rk == readOk.end() || rk->second != readGen)
        {
            syncReadToVram(span, tx.tbp0, tx.tbw, tx.psm, 0u, 0u, w, h);
            if (readOk.size() > 8192u)
                readOk.clear();
            readOk[rkey] = readGen;
        }
        syncWhy = "?";
        (void)g;

        const bool indexed = tx.psm == GS_PSM_T8 || tx.psm == GS_PSM_T4 || tx.psm == GS_PSM_T8H || tx.psm == GS_PSM_T4HL || tx.psm == GS_PSM_T4HH;
        uint64_t key = 0x51ull;
        key = hashMix(key, tx.tbp0);
        key = hashMix(key, tx.tbw);
        key = hashMix(key, tx.psm);
        key = hashMix(key, (static_cast<uint64_t>(w) << 16) | h);
        key = hashMix(key, (static_cast<uint64_t>(st.texa.ta0) << 16) | (static_cast<uint64_t>(st.texa.ta1) << 8) | (st.texa.aem ? 1u : 0u));
        if (indexed)
        {
            key = hashMix(key, (static_cast<uint64_t>(tx.cpsm) << 16) | (static_cast<uint64_t>(tx.csm) << 8) | tx.csa);
            // hash da CLUT so quando ela muda (LoadClut), nao em todo desenho com textura indexada
            if (clutHashGen != clutGen)
            {
                const auto &clut = mem.ClutBuffer();
                clutHash = hashBytes(reinterpret_cast<const uint8_t *>(clut.data()), clut.size() * sizeof(uint16_t), 0x43ull);
                clutHashGen = clutGen;
            }
            key = hashMix(key, clutHash);
        }
        if (replRegion)
            key = hashMix(key, replRegion);
        uint64_t genHash = 0x77ull;
        for (uint32_t p = span.first; p < span.last; ++p)
            genHash = hashMix(genHash, pageGen[p % kPages]);

        uint64_t content = 0;
        auto fast = texFast.find(key);
        if (fast != texFast.end() && fast->second.genHash == genHash)
            content = fast->second.content;
        else
        {
            content = key;
            for (uint32_t p = span.first; p < span.last; ++p)
                content = hashBytes(vram + (static_cast<size_t>(p % kPages) * 8192u), 8192u, content);
            texFast[key] = TexFast{genHash, content};
        }

        ++useSerial;
        auto it = texByContent.find(content);
        if (it != texByContent.end())
        {
            TexEntry &e = it->second;
            e.lastUse = useSerial;
            if (e.replJob)
                pollReplacement(e);
            scale = e.scale;
            pending = e.replJob != 0u;
            texALo = e.alo;
            texAHi = e.ahi;
            return e.tex;
        }

        const size_t newBytes = static_cast<size_t>(w) * h * 4u;
        if (texByContent.size() >= 2048u || texBytes + newBytes > texBudget())
        {
            flushBatch();
            std::vector<std::pair<uint64_t, uint64_t>> byAge;
            byAge.reserve(texByContent.size());
            for (const auto &kv : texByContent)
                byAge.emplace_back(kv.second.lastUse, kv.first);
            std::sort(byAge.begin(), byAge.end());
            for (size_t i = 0; i < byAge.size() / 2u; ++i)
            {
                auto e = texByContent.find(byAge[i].second);
                glDeleteTextures(1, &e->second.tex);
                ps2texrep::cancel(e->second.replJob);
                texBytes -= e->second.bytes;
                texByContent.erase(e);
            }
            lastTex.valid = false;
            static uint32_t s_evictLogs = 0;
            if (s_evictLogs < 20u)
            {
                ++s_evictLogs;
                std::fprintf(stderr, "[GS gl] cache de texturas cheio: metade descartada (%zu restantes, %.1f MB)\n", texByContent.size(),
                             texBytes / 1048576.0);
            }
        }

        scratch.resize(static_cast<size_t>(w) * h);
        mem.DecodeTextureRgba(st, w, h, scratch.data());
        ++gst.newTex;
        GLuint t = 0;
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D, t);
        gc.tex = ~0u;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(w), static_cast<GLsizei>(h), 0, GL_RGBA, GL_UNSIGNED_BYTE, scratch.data());
        TexEntry &e = texByContent.emplace(content, TexEntry{t, useSerial, newBytes}).first->second;
        {
            uint32_t lo = 0xFFFFFFFFu, hi = 0u;
            for (const uint32_t px : scratch)
            {
                lo = std::min(lo, px);
                hi = std::max(hi, px);
            }
            e.alo = texALo = static_cast<uint8_t>(lo >> 24); // the alpha is the top byte
            e.ahi = texAHi = static_cast<uint8_t>(hi >> 24);
        }
        texBytes += newBytes;
        if (ps2texrep::active())
        {
            // textura HD do pacote (nome do PCSX2): carrega numa thread, a original vai ate ficar pronta
            ps2texrep::Request rq;
            rq.vram = vram;
            rq.clut = mem.ClutBuffer().data();
            rq.tbp0 = tx.tbp0;
            rq.tbw = tx.tbw;
            rq.psm = tx.psm;
            rq.tw = tx.tw;
            rq.th = tx.th;
            rq.cpsm = tx.cpsm;
            rq.csa = tx.csa;
            rq.ta0 = st.texa.ta0;
            rq.ta1 = st.texa.ta1;
            rq.aem = st.texa.aem;
            rq.clamp = st.context.clamp;
            rq.tex1 = st.context.tex1;
            rq.miptbp1 = st.context.miptbp1;
            rq.miptbp2 = st.context.miptbp2;
            rq.rgba = scratch.data();
            rq.w = w;
            rq.h = h;
            if (g_ps2MovieActive.load(std::memory_order_relaxed))
            {
                const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
                rq.movie = now - g_ps2MovieLastPictureMs.load(std::memory_order_relaxed) < 10000;
            }
            e.replJob = ps2texrep::submit(rq);
            pending = e.replJob != 0u;
        }
        return t;
    }

    // ------------------------------------------------------------ imagem na resolucao interna direto para a janela
    // A mesma escolha do present da CPU (GSCpuBackend::PresentFromLocalMemory): o buffer de exibicao (ou a fonte que
    // ele acabou usando) a partir de DBX/DBY, no tamanho do quadro. Dois circuitos diferentes misturados e o modo
    // campo (PS2_GS_FIELD_BOB=1) ficam com a imagem da CPU.
    static bool gpuSource(const GSPresentationRequest &r, const PresentationFrame &f, uint32_t &page, uint32_t &fbw, uint32_t &psm, uint32_t &ox,
                          uint32_t &oy)
    {
        static const bool s_fieldBob = [] { const char *e = std::getenv("PS2_GS_FIELD_BOB"); return e && e[0] == '1'; }();
        if (s_fieldBob)
            return false;
        auto setup = [](uint64_t display, uint64_t dispfb)
        {
            return ((dispfb >> 9) & 0x3Fu) != 0u || ((display >> 32) & 0xFFFu) != 0u || ((display >> 44) & 0x7FFu) != 0u ||
                   ((display >> 23) & 0xFu) != 0u;
        };
        const bool v1 = (r.pmode & 1u) && setup(r.display1, r.dispfb1);
        const bool v2 = (r.pmode & 2u) && setup(r.display2, r.dispfb2);
        uint64_t dispfb = 0;
        if (v1 && v2)
        {
            if (((r.pmode >> 7) & 1u) || r.dispfb1 != r.dispfb2 || r.display1 != r.display2)
                return false;
            dispfb = r.dispfb1;
        }
        else if (v1 || v2)
            dispfb = v1 ? r.dispfb1 : r.dispfb2;
        else
            return false;
        page = static_cast<uint32_t>(dispfb & 0x1FFu);
        fbw = static_cast<uint32_t>((dispfb >> 9) & 0x3Fu);
        psm = static_cast<uint32_t>((dispfb >> 15) & 0x1Fu);
        ox = static_cast<uint32_t>((dispfb >> 32) & 0x7FFu);
        oy = static_cast<uint32_t>((dispfb >> 43) & 0x7FFu);
        if (f.usedPreferred)
        {
            // a fonte preferida tem o endereco em blocos
            if (r.preferredSource.fbp & 31u)
                return false;
            page = r.preferredSource.fbp >> 5;
            fbw = r.preferredSource.fbw;
            psm = r.preferredSource.psm;
            ox = oy = 0u;
        }
        else if (f.sourceFbp != page)
        {
            bool found = false;
            for (const GSFrameReg &cf : r.contextFrames)
                if (cf.fbp == f.sourceFbp)
                {
                    page = cf.fbp;
                    fbw = cf.fbw;
                    psm = cf.psm;
                    found = true;
                    break;
                }
            if (!found)
                return false;
            ox = oy = 0u;
        }
        return true;
    }

    // [diag] PS2_GL_HIDUMP="s1,s2,...": o quadro da GPU (resolucao interna) nos segundos dados, em hidump_<s>.ppm.
    void hiDump(GLuint tex, int W, int H)
    {
        static const std::vector<double> s_at = []
        {
            std::vector<double> v;
            if (const char *e = std::getenv("PS2_GL_HIDUMP"))
                for (const char *p = e; *p;)
                {
                    v.push_back(std::atof(p));
                    const char *c = std::strchr(p, ',');
                    if (!c)
                        break;
                    p = c + 1;
                }
            return v;
        }();
        if (s_at.empty())
            return;
        static const auto s_t0 = std::chrono::steady_clock::now();
        static size_t s_next = 0;
        const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - s_t0).count();
        if (s_next >= s_at.size() || t < s_at[s_next])
            return;
        const double at = s_at[s_next++];
        std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4u);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fboFor(tex, 0));
        glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        char path[64];
        std::snprintf(path, sizeof(path), "hidump_%02zu_%.2f.ppm", s_next - 1, at);
        if (std::FILE *f = std::fopen(path, "wb"))
        {
            std::fprintf(f, "P6\n%d %d\n255\n", W, H);
            std::vector<uint8_t> row(static_cast<size_t>(W) * 3u);
            for (int y = 0; y < H; ++y)
            {
                for (int x = 0; x < W; ++x)
                    for (int c = 0; c < 3; ++c)
                        row[static_cast<size_t>(x) * 3u + c] = px[(static_cast<size_t>(y) * W + x) * 4u + c];
                std::fwrite(row.data(), 1, row.size(), f);
            }
            std::fclose(f);
            std::fprintf(stderr, "[GS gl] %s (%dx%d, escala %d)\n", path, W, H, S);
        }
    }

    // Imagem direto da GPU tambem na resolucao nativa (sem descer o buffer de exibicao para a VRAM e montar a imagem na
    // CPU a cada quadro: o glReadPixels esperava a GPU acabar o quadro e travava a thread da GS). Desligada com
    // PS2_GL_GPU_PRESENT=0, com o PS2_GS_TRACE e enquanto o PS2_UN5_UJ grava um Ultimate Jutsu (usam a imagem da CPU).
    bool directPresentOn() const
    {
        static const bool s_on = []
        {
            const char *e = std::getenv("PS2_GL_GPU_PRESENT");
            if (e && e[0] == '0')
                return false;
            const char *tr = std::getenv("PS2_GS_TRACE");
            return !(tr && tr[0] == '1');
        }();
#if defined(_WIN32)
        if (!s_on || g_ps2CpuFrameWanted.load(std::memory_order_relaxed))
            return false;
        GpuPresentShared &g = gpuShared();
        std::lock_guard<std::mutex> lock(g.m);
        return g.shared;
#else
        return false;
#endif
    }

    // A fonte da imagem so pelos registradores (sem a imagem da CPU): um circuito (ou os dois iguais), o buffer de
    // exibicao a partir de DBX/DBY, no tamanho do DISPLAY. Fonte preferida e buffer 0 (o present da CPU olha o conteudo)
    // ficam com a CPU.
    static bool requestSource(const GSPresentationRequest &r, uint32_t &page, uint32_t &fbw, uint32_t &psm, uint32_t &ox, uint32_t &oy,
                              uint32_t &w, uint32_t &h)
    {
        auto setup = [](uint64_t display, uint64_t dispfb)
        {
            return ((dispfb >> 9) & 0x3Fu) != 0u || ((display >> 32) & 0xFFFu) != 0u || ((display >> 44) & 0x7FFu) != 0u ||
                   ((display >> 23) & 0xFu) != 0u;
        };
        const bool v1 = (r.pmode & 1u) && setup(r.display1, r.dispfb1);
        const bool v2 = (r.pmode & 2u) && setup(r.display2, r.dispfb2);
        uint64_t dispfb = 0, display = 0;
        if (v1 && v2)
        {
            if (((r.pmode >> 7) & 1u) || r.dispfb1 != r.dispfb2 || r.display1 != r.display2)
                return false;
            dispfb = r.dispfb1;
            display = r.display1;
        }
        else if (v1 || v2)
        {
            dispfb = v1 ? r.dispfb1 : r.dispfb2;
            display = v1 ? r.display1 : r.display2;
        }
        else
            return false;
        page = static_cast<uint32_t>(dispfb & 0x1FFu);
        fbw = static_cast<uint32_t>((dispfb >> 9) & 0x3Fu);
        psm = static_cast<uint32_t>((dispfb >> 15) & 0x1Fu);
        ox = static_cast<uint32_t>((dispfb >> 32) & 0x7FFu);
        oy = static_cast<uint32_t>((dispfb >> 43) & 0x7FFu);
        if (page == 0u || (r.hasPreferredSource && r.preferredDestFbp == page))
            return false;
        const uint32_t dw = static_cast<uint32_t>((display >> 32) & 0x0FFFu), dh = static_cast<uint32_t>((display >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display >> 23) & 0x0Fu);
        w = (dw + 1u) / (magh + 1u);
        h = dh + 1u;
        if (w < 64u || h < 64u)
        {
            w = 640u;
            h = 448u;
        }
        w = std::min(w, 640u);
        h = std::min(h, 512u);
        static const bool s_fieldBob = [] { const char *e = std::getenv("PS2_GS_FIELD_BOB"); return e && e[0] == '1'; }();
        return !s_fieldBob;
    }

    // Na resolucao interna (ou com a imagem direta da GPU) o quadro vai para uma das texturas divididas com a janela;
    // senao (ou sem como achar o alvo) a janela usa a imagem da CPU.
    void publishGpuFrame(const GSPresentationRequest &r, const PresentationFrame &f)
    {
        gpuCat(GC_PRESENT);
        uint32_t page = 0, fbw = 0, psm = 0, ox = 0, oy = 0;
        if (!((S > 1 || directPresentOn()) && f && gpuSource(r, f, page, fbw, psm, ox, oy) && publishSource(page, fbw, psm, ox, oy, f.width, f.height)))
            unpublish();
    }

    void unpublish()
    {
#if defined(_WIN32)
        GpuPresentShared &g = gpuShared();
        std::lock_guard<std::mutex> lock(g.m);
        g.published = -1;
#endif
    }

    bool publishSource(uint32_t page, uint32_t fbw, uint32_t psm, uint32_t ox, uint32_t oy, uint32_t fw, uint32_t fh)
    {
#if defined(_WIN32)
        GpuPresentShared &g = gpuShared();
        Target *t = nullptr;
        {
            auto it = targets.find(static_cast<uint64_t>(page) << 1);
            if (it != targets.end() && it->second.fbw == fbw && is16(it->second.psm) == is16(psm) && !isZ(psm) &&
                ox + fw <= it->second.texW && oy + fh <= static_cast<uint32_t>(kTargetH))
                t = &it->second;
        }
        if (!t)
            return false;
        prepare(*t, oy + fh); // linhas que a CPU reescreveu (filme, transferencias) sobem antes
        flushBatch();
        int k = 0;
        GLsync done = nullptr;
        {
            std::lock_guard<std::mutex> lock(g.m);
            while (k == g.published || k == g.held)
                ++k;
            done = g.slots[k].done;
            g.slots[k].done = nullptr;
        }
        if (done)
        {
            glWaitSync(done, 0, GL_TIMEOUT_IGNORED); // a janela terminou de desenhar com esta textura
            glDeleteSync(done);
        }
        GpuPresentShared::Slot &sl = g.slots[k]; // so esta thread mexe num quadro que nao e o publicado nem o da janela
        const int W = static_cast<int>(fw) * S, H = static_cast<int>(fh) * S;
        GLuint tex = sl.tex;
        if (!tex)
        {
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        }
        if (!sl.tex || sl.w != W || sl.h != H)
        {
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        }
        glDirty = true;
        glUseProgram(presentProgram);
        glBindVertexArray(emptyVao);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, t->tex);
        glUniform2i(upOrg, static_cast<GLint>(ox) * S, static_cast<GLint>(oy) * S);
        glBindFramebuffer(GL_FRAMEBUFFER, fboFor(tex, 0));
        glViewport(0, 0, W, H);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDepthMask(0);
        glColorMask(1, 1, 1, 1);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(vao);
        glUseProgram(program);
        hiDump(tex, W, H);
        GLsync ready = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        glFlush(); // a cerca precisa chegar na GPU para a outra thread poder esperar por ela
        GLsync old = nullptr;
        {
            std::lock_guard<std::mutex> lock(g.m);
            old = sl.ready;
            sl.tex = tex;
            sl.w = W;
            sl.h = H;
            sl.ready = ready;
            g.published = k;
        }
        if (old)
            glDeleteSync(old);
        return true;
#else
        (void)page;
        (void)fbw;
        (void)psm;
        (void)ox;
        (void)oy;
        (void)fw;
        (void)fh;
        return false;
#endif
    }

    // ------------------------------------------------------------ mistura da GS em equacoes do OpenGL
    struct BlendCfg
    {
        int shaderBlend;
        GLenum eq, src, dst;
        bool approx;
    };

    // Cor = ((A - B) * C >> 7) + D, com A/B/D em {Cs, Cd, 0} e C em {As, Ad, FIX}.
    static BlendCfg blendConfig(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
    {
        const bool ad = c == 1u;
        const GLenum F = ad ? GL_DST_ALPHA : GL_SRC1_ALPHA;
        const GLenum F1 = ad ? GL_ONE_MINUS_DST_ALPHA : GL_ONE_MINUS_SRC1_ALPHA;
        const GLenum ADD = GL_FUNC_ADD, SUB = GL_FUNC_SUBTRACT, REV = GL_FUNC_REVERSE_SUBTRACT;
        a = std::min<uint32_t>(a, 2u);
        b = std::min<uint32_t>(b, 2u);
        d = std::min<uint32_t>(d, 2u);
        if (a == b)
        {
            if (d == 0u)
                return {0, ADD, GL_ONE, GL_ZERO, false};
            if (d == 1u)
                return {0, ADD, GL_ZERO, GL_ONE, false};
            return {4, ADD, GL_ONE, GL_ZERO, false};
        }
        const uint32_t k = a * 9u + b * 3u + d; // Cs=0 Cd=1 zero=2
        switch (k)
        {
        case 0 * 9 + 1 * 3 + 1: return {0, ADD, F, F1, false};          // (Cs-Cd)X+Cd
        case 0 * 9 + 1 * 3 + 0: return {0, ADD, GL_ONE, GL_ZERO, true}; // (Cs-Cd)X+Cs
        case 0 * 9 + 1 * 3 + 2: return {0, SUB, F, F, false};           // (Cs-Cd)X
        case 0 * 9 + 2 * 3 + 1: return {0, ADD, F, GL_ONE, false};      // CsX+Cd
        case 0 * 9 + 2 * 3 + 0: return ad ? BlendCfg{0, ADD, GL_ONE, GL_ZERO, true} : BlendCfg{2, ADD, GL_ONE, GL_ZERO, false};
        case 0 * 9 + 2 * 3 + 2: return ad ? BlendCfg{0, ADD, F, GL_ZERO, false} : BlendCfg{1, ADD, GL_ONE, GL_ZERO, false};
        case 1 * 9 + 0 * 3 + 0: return {0, ADD, F1, F, false};          // (Cd-Cs)X+Cs
        case 1 * 9 + 0 * 3 + 1: return {0, ADD, GL_ZERO, GL_ONE, true}; // (Cd-Cs)X+Cd
        case 1 * 9 + 0 * 3 + 2: return {0, REV, F, F, false};           // (Cd-Cs)X
        case 1 * 9 + 2 * 3 + 0: return {0, ADD, GL_ONE, F, false};      // CdX+Cs
        case 1 * 9 + 2 * 3 + 1: return {0, ADD, GL_ZERO, GL_ONE, true}; // CdX+Cd
        case 1 * 9 + 2 * 3 + 2: return {0, ADD, GL_ZERO, F, false};     // CdX
        case 2 * 9 + 0 * 3 + 0: return ad ? BlendCfg{0, ADD, F1, GL_ZERO, false} : BlendCfg{3, ADD, GL_ONE, GL_ZERO, false};
        case 2 * 9 + 0 * 3 + 1: return {0, REV, F, GL_ONE, false};      // Cd-CsX
        case 2 * 9 + 0 * 3 + 2: return {4, ADD, GL_ONE, GL_ZERO, false}; // -CsX -> 0
        case 2 * 9 + 1 * 3 + 0: return {0, SUB, GL_ONE, F, false};      // Cs-CdX
        case 2 * 9 + 1 * 3 + 1: return {0, ADD, GL_ZERO, F1, false};    // Cd(1-X)
        case 2 * 9 + 1 * 3 + 2: return {4, ADD, GL_ONE, GL_ZERO, false}; // -CdX -> 0
        default: return {0, ADD, GL_ONE, GL_ZERO, true};
        }
    }

    // Mistura com Ad (C=1): o alvo guarda o alfa em a/255 e o GL_DST_ALPHA daria Ad/255 em vez de Ad/128 (o 0x80 do
    // PS2 = 1.0 virava 0.5). Ex.: tone shade do Naruto 4 caudas no UN5 (ALPHA=0x52, Cd - Cs*Ad, escurece o corpo pelo
    // alfa que o modelo deixou). PS2_GL_DSTREAD=0 volta ao GL_DST_ALPHA.
    // PS2_GL_NATIVE_SCALE=0: reducoes de alvo (bloom) na resolucao interna inteira, como antes.
    static bool nativeScaleOn()
    {
        static const bool on = [] { const char *e = std::getenv("PS2_GL_NATIVE_SCALE"); return !(e && e[0] == '0'); }();
        return on;
    }
    static bool dstReadOn()
    {
        static const bool on = [] { const char *e = std::getenv("PS2_GL_DSTREAD"); return !(e && e[0] == '0'); }();
        return on;
    }
    GLuint dstTex = 0;
    uint32_t dstW = 0;
    // Copia para dstTex a caixa do lote (recortada pelo scissor) do alvo de cor, nas mesmas coordenadas.
    void copyDst(const GlDrawState &s)
    {
        gpuCat(GC_DSTREAD);
        uint32_t texW = 0;
        for (const auto &kv : targets)
            if (kv.second.tex == s.colorTex)
                texW = kv.second.texW;
        if (!texW)
            return;
        if (!dstTex || dstW < texW)
        {
            if (dstTex)
            {
                for (auto f = fbos.begin(); f != fbos.end();)
                {
                    if ((f->first >> 32) == dstTex)
                    {
                        glDeleteFramebuffers(1, &f->second);
                        f = fbos.erase(f);
                    }
                    else
                        ++f;
                }
                glDeleteTextures(1, &dstTex);
            }
            dstW = std::max(dstW, texW);
            glGenTextures(1, &dstTex);
            glBindTexture(GL_TEXTURE_2D, dstTex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(dstW) * S, kTargetH * S, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        }
        const int x0 = std::max(s.sx0, static_cast<int>(std::floor(bbX0)) - 1);
        const int y0 = std::max(s.sy0, static_cast<int>(std::floor(bbY0)) - 1);
        const int x1 = std::min({s.sx1 + 1, static_cast<int>(std::ceil(bbX1)) + 1, static_cast<int>(texW)});
        const int y1 = std::min({s.sy1 + 1, static_cast<int>(std::ceil(bbY1)) + 1, kTargetH});
        glDirty = true; // tudo vai de novo no desenho (FBO, scissor, textura)
        ++gst.blits;
        if (x1 > x0 && y1 > y0)
        {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fboFor(s.colorTex, 0));
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fboFor(dstTex, 0));
            glDisable(GL_SCISSOR_TEST);
            glBlitFramebuffer(x0 * S, y0 * S, x1 * S, y1 * S, x0 * S, y0 * S, x1 * S, y1 * S, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        }
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, dstTex);
        glActiveTexture(GL_TEXTURE0);
    }

    // ------------------------------------------------------------ desenho
    void flushBatch()
    {
        if (!hasCur || verts.empty())
        {
            verts.clear();
            return;
        }
        const GlDrawState &s = cur;
        if (s.dstRead)
            copyDst(s);
        gpuCat(s.texScale > 1 ? GC_DRAWRT : GC_DRAW);
        if (statsOn())
        {
            const double area = std::max(0.0, double(bbX1 - bbX0)) * std::max(0.0, double(bbY1 - bbY0)) * S * S;
            gpuPix[s.texScale > 1 ? GC_DRAWRT : GC_DRAW] += area;
            if (s.tme && s.linear)
            {
                const int why = s.texScale > 1 || s.texNative ? 3 : s.texDepth ? 4 : s.texaMode != 0 ? 1
                              : (s.wrapU > 1 || s.wrapV > 1) ? 2 : (s.texOx || s.texOy) ? 5 : 0;
                linPix[why] += area;
            }
        }
        // PS2_GL_STATECACHE=0: manda tudo a cada lote, como antes (para comparar se aparecer erro de imagem)
        static const bool s_cache = [] { const char *e = std::getenv("PS2_GL_STATECACHE"); return !(e && e[0] == '0'); }();
        if (!s_cache)
        {
            glDirty = true;
            uValid = false;
            uAfail = -1;
            vboOffset = vboBytes; // VBO orfao em todo lote
        }
        if (glDirty)
        {
            std::memset(&gc, 0xFF, sizeof(gc)); // nada bate: tudo vai de novo
            glViewport(0, 0, kTargetW * S, kTargetH * S);
            glEnable(GL_SCISSOR_TEST);
            glUseProgram(program);
            glBindVertexArray(vao);
            glBindBuffer(GL_ARRAY_BUFFER, vbo);
            gst.binds += 5u;
        }
        const GLuint fbo = fboFor(s.colorTex, s.depthTex);
        glDirty = false; // (o fboFor de um FBO novo marca)
        if (gc.fbo != fbo)
        {
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            gc.fbo = fbo;
            ++gst.binds;
        }
        const GLint sw = std::max(0, s.sx1 - s.sx0 + 1), sh = std::max(0, s.sy1 - s.sy0 + 1);
        if (gc.sx != s.sx0 || gc.sy != s.sy0 || gc.sw != sw || gc.sh != sh)
        {
            glScissor(s.sx0 * S, s.sy0 * S, sw * S, sh * S);
            gc.sx = s.sx0;
            gc.sy = s.sy0;
            gc.sw = sw;
            gc.sh = sh;
            ++gst.binds;
        }
        const size_t bytes = verts.size() * sizeof(Vertex);
        if (bytes > vboBytes || vboOffset + bytes > vboBytes)
        {
            vboBytes = std::max(std::max(vboBytes, bytes), kVboRingBytes);
            glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(vboBytes), nullptr, GL_STREAM_DRAW); // orfao: o anel deu a volta
            vboOffset = 0;
            ++gst.orphans;
        }
        glBufferSubData(GL_ARRAY_BUFFER, static_cast<GLintptr>(vboOffset), static_cast<GLsizeiptr>(bytes), verts.data());
        const GLint first = static_cast<GLint>(vboOffset / sizeof(Vertex));
        vboOffset += bytes;

        const GLuint tex = s.tme ? s.tex : 0u;
        if (gc.tex != tex)
        {
            glBindTexture(GL_TEXTURE_2D, tex);
            gc.tex = tex;
            ++gst.binds;
        }
        {
            const GlDrawState &p = uLast;
            const bool all = !uValid;
            uint64_t n = 0;
#define PS2GL_U1(field)                    \
    if (all || s.field != p.field)         \
    {                                      \
        glUniform1i(u.field, s.field);     \
        ++n;                               \
    }
            PS2GL_U1(tme)
            PS2GL_U1(iip)
            PS2GL_U1(coordMode)
            PS2GL_U1(linear)
            PS2GL_U1(tfx)
            PS2GL_U1(tcc)
            PS2GL_U1(texaMode)
            PS2GL_U1(texDepth)
            PS2GL_U1(ate)
            PS2GL_U1(atst)
            PS2GL_U1(aref)
            PS2GL_U1(fge)
            PS2GL_U1(fba)
            PS2GL_U1(shaderBlend)
            PS2GL_U1(blendFix)
            PS2GL_U1(pabe)
            PS2GL_U1(fb16)
            PS2GL_U1(texScale)
            PS2GL_U1(dstRead)
            PS2GL_U1(blendSel)
            PS2GL_U1(texNative)
            PS2GL_U1(dstNative)
#undef PS2GL_U1
            if (all || s.texW != p.texW || s.texH != p.texH)
                glUniform2i(u.texSize, s.texW, s.texH), ++n;
            if (all || s.texOx != p.texOx || s.texOy != p.texOy)
                glUniform2i(u.texOrigin, s.texOx, s.texOy), ++n;
            if (all || s.wrapU != p.wrapU || s.wrapV != p.wrapV)
                glUniform2i(u.wrap, s.wrapU, s.wrapV), ++n;
            if (all || s.minU != p.minU || s.maxU != p.maxU || s.minV != p.minV || s.maxV != p.maxV)
                glUniform4i(u.region, s.minU, s.maxU, s.minV, s.maxV), ++n;
            if (all || s.ta0 != p.ta0 || s.ta1 != p.ta1 || s.aem != p.aem)
                glUniform3i(u.texa, s.ta0, s.ta1, s.aem), ++n;
            if (all || s.fogR != p.fogR || s.fogG != p.fogG || s.fogB != p.fogB)
                glUniform3f(u.fogCol, static_cast<float>(s.fogR), static_cast<float>(s.fogG), static_cast<float>(s.fogB)), ++n;
            if (all || s.fix != p.fix)
                glUniform1f(u.fix, static_cast<float>(s.fix)), ++n;
            uLast = s;
            uValid = true;
            gst.uniforms += n;
        }

        const GLint blend = (s.abe && !s.dstRead) ? 1 : 0;
        if (gc.blend != blend)
        {
            if (blend)
                glEnable(GL_BLEND);
            else
                glDisable(GL_BLEND);
            gc.blend = blend;
            ++gst.binds;
        }
        if (blend)
        {
            if (gc.eq != s.eq)
            {
                glBlendEquationSeparate(s.eq, GL_FUNC_ADD);
                gc.eq = s.eq;
                ++gst.binds;
            }
            if (gc.src != s.src || gc.dst != s.dst)
            {
                glBlendFuncSeparate(s.src, s.dst, GL_ONE, GL_ZERO);
                gc.src = s.src;
                gc.dst = s.dst;
                ++gst.binds;
            }
        }

        const GLint depth = s.zte ? 1 : 0;
        if (gc.depth != depth)
        {
            if (depth)
                glEnable(GL_DEPTH_TEST);
            else
                glDisable(GL_DEPTH_TEST);
            gc.depth = depth;
            ++gst.binds;
        }
        if (s.zte)
        {
            static const GLenum kZ[4] = {GL_NEVER, GL_ALWAYS, GL_GEQUAL, GL_GREATER};
            const GLenum zf = kZ[s.ztst & 3];
            if (gc.depthFunc != zf)
            {
                glDepthFunc(zf);
                gc.depthFunc = zf;
                ++gst.binds;
            }
        }

        const GLenum mode = s.topology == 1 ? GL_LINES : GL_TRIANGLES;
        const GLsizei count = static_cast<GLsizei>(verts.size());
        ++watchBatch;
        std::vector<uint8_t> watchBefore;
        std::vector<int> watchHit;
        if (curFbp == watchFbp && watchOn())
        {
            for (size_t i = 0; i < watchPts.size(); ++i)
                if (watchPts[i].x + 2 >= bbX0 && watchPts[i].x - 2 <= bbX1 && watchPts[i].y + 2 >= bbY0 && watchPts[i].y - 2 <= bbY1)
                    watchHit.push_back(static_cast<int>(i));
            if (!watchHit.empty())
            {
                glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
                watchBefore.resize(watchHit.size() * 9u * 4u);
                for (size_t k = 0; k < watchHit.size(); ++k)
                    glReadPixels(watchPts[watchHit[k]].x * S - 1, watchPts[watchHit[k]].y * S - 1, 3, 3, GL_RGBA, GL_UNSIGNED_BYTE, watchBefore.data() + k * 36u);
            }
        }
        ++gst.batches;
        gst.verts += static_cast<uint64_t>(count);
        // sampler bilinear so durante este desenho (os outros programas e o texelFetch nao o usam)
        const bool hwSampler = hwFilter && s.tme && s.linear && s.wrapU <= 1 && s.wrapV <= 1;
        if (hwSampler)
            glBindSampler(0, linearSamplers[(s.wrapU & 1) | ((s.wrapV & 1) << 1)]);
        GLint at = 0;
        GLsizei n = count;
        auto pass = [&](int afailPass, bool r, bool g, bool b, bool a, bool z)
        {
            if (uAfail != afailPass)
            {
                glUniform1i(u.afailPass, afailPass);
                uAfail = afailPass;
                ++gst.uniforms;
            }
            const GLint cm = (r ? 1 : 0) | (g ? 2 : 0) | (b ? 4 : 0) | (a ? 8 : 0);
            if (gc.colorMask != cm)
            {
                glColorMask(r, g, b, a);
                gc.colorMask = cm;
                ++gst.binds;
            }
            const GLint dm = z ? 1 : 0;
            if (gc.depthMask != dm)
            {
                glDepthMask(dm);
                gc.depthMask = dm;
                ++gst.binds;
            }
            glDrawArrays(mode, first + at, n);
            ++gst.draws;
        };
        const bool mr = s.maskR != 0, mg = s.maskG != 0, mb = s.maskB != 0, ma = s.maskA != 0;
        const bool zw = s.zte && s.zwrite;
        if (!s.ate || s.atst == 1)
            pass(0, mr, mg, mb, ma, zw);
        else
        {
            // A batch where every pixel passes, or none does, needs one of the two passes only: the other would throw
            // all its pixels away.
            const int settled = s.atst != 0 && s.afail != 0 ? settledAlphaTest() : 0;
            // See-through sheets one over the other (smoke): what passes there is only as solid as the draw's opacity,
            // so the soft edge of a sheet further back is seen through the nearer one and must be there before the
            // nearer one's depth. The batch in two passes hid those edges: each sheet showed a hard outline. Here each
            // strip gets its two passes, in the game's order. Opaque things (leaves, hair) stay as one batch.
            if (settled == 0 && zw && (s.afail == 1 || s.afail == 3) && s.atst != 0 && s.abe && s.topology == 0 &&
                (s.aref < 0x70 || s.dst == GL_ONE) && !evenAlpha())
            {
                for (GLsizei from = 0; from < count; from += n)
                {
                    at = from;
                    n = static_cast<GLsizei>(stripLength(static_cast<size_t>(from)));
                    pass(0, mr, mg, mb, ma, true);
                    pass(1, mr, mg, mb, ma && s.afail == 1, false);
                }
                at = 0;
                n = count;
            }
            else
            {
            if (s.atst != 0 && settled >= 0)
                pass(0, mr, mg, mb, ma, zw);
            else if (settled < 0)
                ++gst.settled;
            if (settled > 0)
                ++gst.settled;
            switch (settled > 0 ? 0 : s.afail)
            {
            case 1: // FB_ONLY
                pass(1, mr, mg, mb, ma, false);
                break;
            case 2: // ZB_ONLY
                if (zw)
                    pass(1, false, false, false, false, true);
                break;
            case 3: // RGB_ONLY
                pass(1, mr, mg, mb, false, false);
                break;
            default:
                break;
            }
            }
        }
        if (hwSampler)
            glBindSampler(0, 0);
        if (!watchHit.empty())
        {
            if (std::FILE *wf = std::fopen("gl_watch.txt", "a"))
            {
                std::vector<uint8_t> after(watchHit.size() * 36u);
                for (size_t k = 0; k < watchHit.size(); ++k)
                    glReadPixels(watchPts[watchHit[k]].x * S - 1, watchPts[watchHit[k]].y * S - 1, 3, 3, GL_RGBA, GL_UNSIGNED_BYTE, after.data() + k * 36u);
                for (size_t k = 0; k < watchHit.size(); ++k)
                {
                    const uint8_t *b = watchBefore.data() + k * 36u, *a = after.data() + k * 36u;
                    int maxd = 0;
                    for (int i = 0; i < 36; ++i)
                        maxd = std::max(maxd, std::abs(int(a[i]) - int(b[i])));
                    if (maxd == 0)
                        continue;
                    std::fprintf(wf, "present %llu lote %llu ponto (%d,%d) %d vertices caixa (%.1f,%.1f)-(%.1f,%.1f) | %s\n",
                                 static_cast<unsigned long long>(watchPresent), static_cast<unsigned long long>(watchBatch),
                                 watchPts[watchHit[k]].x, watchPts[watchHit[k]].y, static_cast<int>(verts.size()), bbX0, bbY0, bbX1, bbY1, curDesc);
                    for (int row = 2; row >= 0; --row)
                    {
                        std::fprintf(wf, "   ");
                        for (int col = 0; col < 3; ++col)
                        {
                            const int i = (row * 3 + col) * 4;
                            std::fprintf(wf, " %3d,%3d,%3d,%3d -> %3d,%3d,%3d,%3d |", b[i], b[i + 1], b[i + 2], b[i + 3], a[i], a[i + 1], a[i + 2],
                                         a[i + 3]);
                        }
                        std::fprintf(wf, "\n");
                    }
                }
                std::fclose(wf);
            }
        }
        verts.clear();
        bbX0 = bbY0 = 1e9f;
        bbX1 = bbY1 = -1e9f;
    }

    void submit(const GSPrimitiveBatch &batch)
    {
        const GSDrawState &st = batch.state;
        const GSContext &c = st.context;
        const uint32_t type = st.prim.type;
        if (c.frame.fbw == 0u || batch.vertexCount == 0u || type > GS_PRIM_SPRITE)
            return;

        const int sx0 = std::min<int>(c.scissor.x0, kTargetW - 1), sy0 = std::min<int>(c.scissor.y0, kTargetH - 1);
        const int sx1 = std::min<int>(c.scissor.x1, kTargetW - 1), sy1 = std::min<int>(c.scissor.y1, kTargetH - 1);
        if (sx1 < sx0 || sy1 < sy0)
            return;
        const uint32_t rows = static_cast<uint32_t>(sy1 + 1);

        const uint64_t test = c.test;
        const bool zte = ((test >> 16) & 1u) != 0u;
        const uint32_t ztst = static_cast<uint32_t>((test >> 17) & 3u);
        const bool zwrite = zte && !c.zbuf.zmask;

        Target &ct = target(c.frame.fbp, c.frame.fbw, c.frame.psm, false);
        prepare(ct, rows);
        if (S > 1 && static_cast<uint32_t>(sx0) < ct.texW && static_cast<uint32_t>(sx1) >= ct.texW)
        {
            float vx1 = -1e30f;
            for (uint32_t i = 0; i < batch.vertexCount; ++i)
                vx1 = std::max(vx1, batch.vertices[i].x - static_cast<float>(c.xyoffset.ofx) / 16.0f);
            if (vx1 > static_cast<float>(ct.texW))
                GsTrace::note("gl-alem-fbw", "GL: desenho alem do FBW*64 (fbp=%u fbw=%u x ate %.0f): cortado na resolucao interna", c.frame.fbp,
                              c.frame.fbw, vx1);
        }
        Target *zt = nullptr;
        if (zte && (ztst >= 2u || zwrite))
        {
            zt = &target(c.zbuf.zbp, c.frame.fbw, c.zbuf.psm, true);
            prepare(*zt, rows);
        }

        GlDrawState s;
        zeroDrawState(s);
        s.colorTex = ct.tex;
        s.depthTex = zt ? zt->tex : 0u;
        s.topology = (type == GS_PRIM_LINE || type == GS_PRIM_LINESTRIP) ? 1 : 0;
        s.iip = st.prim.iip ? 1 : 0;
        uint8_t tLo = 0, tHi = 255; // alpha range of the texture
        s.sx0 = sx0;
        s.sy0 = sy0;
        s.sx1 = sx1;
        s.sy1 = sy1;

        const uint32_t texW = 1u << std::min<uint32_t>(c.tex0.tw, 10u);
        const uint32_t texH = 1u << std::min<uint32_t>(c.tex0.th, 10u);
        if (st.prim.tme)
        {
            TexBind tb;
            if (hiresOn && c.tex0.tbp0 == hiresTbp && c.tex0.psm == GS_PSM_CT32 && texW == hiresW && texH == hiresH)
            {
                tb.tex = hiresTex; // UN5: print do bloqueio de UJ na resolucao interna (un5HiresPoll)
                tb.ox = tb.oy = 0;
                tb.texaMode = 0;
                tb.depth = 0;
                tb.scaled = true;
                tb.scale = hiresScale;
            }
            else if (!targetAsTexture(batch, &ct, zt, tb))
            {
                int hdScale = 1;
                tb.tex = decodedTexture(st, texW, texH, hdScale);
                tLo = texALo;
                tHi = texAHi;
                tb.ox = tb.oy = 0;
                tb.texaMode = 0;
                if (hdScale > 1)
                {
                    tb.scaled = true; // textura HD do pacote: amostrada como um alvo em alta (texelHi)
                    tb.scale = hdScale;
                }
            }
            s.tme = 1;
            s.tex = tb.tex;
            s.texOx = tb.ox;
            s.texOy = tb.oy;
            s.texaMode = tb.texaMode;
            s.texDepth = tb.depth;
            s.texScale = tb.scale > 0 ? tb.scale : (tb.scaled ? S : 1);
            if (S > 1 && nativeScaleOn() && tb.fromTarget && tb.scale == 0)
            {
                // Reducao de um alvo por sprite (o bloom do UN5: fb0 512 -> 256 -> 128 -> 64 e volta): na resolucao
                // interna a copia reduzida guardava S vezes mais detalhe e o brilho virava uma copia nitida do
                // personagem (fantasma). Como o "Native Scaling" do PCSX2: o destino fica com o conteudo nativo.
                bool down = false;
                if (type == GS_PRIM_SPRITE && batch.vertexCount >= 2u)
                {
                    const GSVertex &a = batch.vertices[0], &b = batch.vertices[1];
                    auto tc = [&](const GSVertex &v, float &uu, float &vv)
                    {
                        if (st.prim.fst)
                        {
                            uu = static_cast<float>(v.u) / 16.0f;
                            vv = static_cast<float>(v.v) / 16.0f;
                        }
                        else
                        {
                            const float q = std::fabs(v.q) > 1e-8f ? v.q : 1.0f;
                            uu = v.s / q * static_cast<float>(texW);
                            vv = v.t / q * static_cast<float>(texH);
                        }
                    };
                    float ua, va, ub, vb;
                    tc(a, ua, va);
                    tc(b, ub, vb);
                    const float dx = std::fabs(b.x - a.x), dy = std::fabs(b.y - a.y);
                    down = (dx > 0.0f && std::fabs(ub - ua) >= 1.5f * dx) || (dy > 0.0f && std::fabs(vb - va) >= 1.5f * dy);
                }
                s.texNative = tb.native ? 1 : 0;
                s.dstNative = (down || (ct.nativeLook && tb.native)) ? 1 : 0;
            }
            s.ta0 = st.texa.ta0;
            s.ta1 = st.texa.ta1;
            s.aem = st.texa.aem ? 1 : 0;
            s.coordMode = (type == GS_PRIM_SPRITE || st.prim.fst) ? 0 : 1;
            s.linear = st.linearFilter ? 1 : 0;
            s.tfx = c.tex0.tfx;
            s.tcc = c.tex0.tcc;
            s.texW = static_cast<int32_t>(texW);
            s.texH = static_cast<int32_t>(texH);
            const uint64_t clamp = c.clamp;
            s.wrapU = static_cast<int32_t>(clamp & 3u);
            s.wrapV = static_cast<int32_t>((clamp >> 2) & 3u);
            s.minU = static_cast<int32_t>((clamp >> 4) & 0x3FFu);
            s.maxU = static_cast<int32_t>((clamp >> 14) & 0x3FFu);
            s.minV = static_cast<int32_t>((clamp >> 24) & 0x3FFu);
            s.maxV = static_cast<int32_t>((clamp >> 34) & 0x3FFu);
        }

        s.ate = (test & 1u) ? 1 : 0;
        s.atst = static_cast<int32_t>((test >> 1) & 7u);
        s.aref = static_cast<int32_t>((test >> 4) & 0xFFu);
        s.afail = static_cast<int32_t>((test >> 12) & 3u);
        if (s.afail == 3 && c.frame.psm != GS_PSM_CT32)
            s.afail = 1; // RGB_ONLY so existe no CT32
        if ((test >> 14) & 1u)
            GsTrace::note("gl-date", "GL: DATE (teste de alpha do destino) ainda nao implementado");
        s.fge = st.prim.fge ? 1 : 0;
        s.fogR = st.fogR;
        s.fogG = st.fogG;
        s.fogB = st.fogB;
        s.fba = ((c.fba & 1u) != 0u && c.frame.psm != GS_PSM_CT24) ? 1 : 0;
        s.fb16 = is16(c.frame.psm) ? 1 : 0;

        if (st.prim.abe)
        {
            const uint64_t al = c.alpha;
            const uint32_t asel = al & 3u, bsel = (al >> 2) & 3u, csel = (al >> 4) & 3u, dsel = (al >> 6) & 3u;
            // as 256 combinacoes do registro ALPHA, calculadas uma vez (o switch errava o desvio a cada primitiva)
            static const auto s_blend = []
            {
                std::array<BlendCfg, 256> t;
                for (uint32_t i = 0; i < 256u; ++i)
                    t[i] = blendConfig(i & 3u, (i >> 2) & 3u, (i >> 4) & 3u, (i >> 6) & 3u);
                return t;
            }();
            const BlendCfg &bc = s_blend[al & 0xFFu];
            if ((bc.approx || csel == 1u) && !(csel == 1u && dstReadOn()))
                GsTrace::note("gl-blend-aprox", "GL: mistura ALPHA=0x%02x aproximada (A=%u B=%u C=%u D=%u)", static_cast<unsigned>(al & 0xFFu), asel, bsel,
                              csel, dsel);
            s.abe = 1;
            s.dstRead = (csel == 1u && dstReadOn()) ? 1 : 0;
            s.blendSel = s.dstRead ? static_cast<int32_t>(al & 0xFFu) : 0;
            s.shaderBlend = s.dstRead ? 0 : bc.shaderBlend;
            s.eq = bc.eq;
            s.src = bc.src;
            s.dst = bc.dst;
            s.blendFix = csel == 2u ? 1 : 0;
            s.fix = static_cast<int32_t>((al >> 32) & 0xFFu);
            s.pabe = st.pabe ? 1 : 0;
            if (st.pabe && !(asel == 0u && bsel == 1u && dsel == 1u))
                GsTrace::note("gl-pabe", "GL: PABE com ALPHA=0x%02x aproximado", static_cast<unsigned>(al & 0xFFu));
        }

        s.zte = zt ? 1 : 0;
        s.ztst = static_cast<int32_t>(ztst);
        s.zwrite = (zt && zwrite) ? 1 : 0;
        if (zte && !zt && ztst == 0u)
            return; // ZTST NEVER: nada passa

        const uint32_t msk = c.frame.fbmsk;
        auto chan = [&](uint32_t shift) -> int32_t
        {
            const uint32_t m = (msk >> shift) & 0xFFu;
            if (m != 0u && m != 0xFFu)
                GsTrace::note("gl-fbmsk", "GL: FBMSK parcial 0x%08x aproximado por canal", msk);
            return m == 0xFFu ? 0 : 1;
        };
        s.maskR = chan(0);
        s.maskG = chan(8);
        s.maskB = chan(16);
        s.maskA = (c.frame.psm == GS_PSM_CT24 || (precise && c.frame.psm == GS_PSM_Z24)) ? 0 : chan(24);
        if (!((st.colclamp & 1u) != 0u))
            GsTrace::note("gl-colclamp", "GL: COLCLAMP=0 (cor da a volta) desenhado com saturacao");

        if (!hasCur || !sameDrawState(s, cur))
        {
            flushBatch();
            cur = s;
            hasCur = true;
            curTexALo = tLo;
            curTexAHi = tHi;
            curFbp = c.frame.fbp;
            if (watchOn())
                std::snprintf(curDesc, sizeof(curDesc),
                              "prim%u tme%d abe%d fst%d fb=%u psm%x msk%08x z=%u psm%x zmsk%d tex tbp=%u w%u psm%x %ux%u tfx%u tcc%u cbp=%u clamp=%llx tex1=%llx "
                              "alpha=%llx test=%llx fba%u pabe%u scis %u,%u-%u,%u xyoff %.2f,%.2f",
                              type, st.prim.tme ? 1 : 0, st.prim.abe ? 1 : 0, st.prim.fst ? 1 : 0, c.frame.fbp, c.frame.psm, c.frame.fbmsk,
                              c.zbuf.zbp, c.zbuf.psm, c.zbuf.zmask ? 1 : 0, c.tex0.tbp0, c.tex0.tbw, c.tex0.psm, 1u << c.tex0.tw, 1u << c.tex0.th,
                              c.tex0.tfx, c.tex0.tcc, c.tex0.cbp, static_cast<unsigned long long>(c.clamp), static_cast<unsigned long long>(c.tex1),
                              static_cast<unsigned long long>(c.alpha), static_cast<unsigned long long>(c.test), static_cast<unsigned>(c.fba), static_cast<unsigned>(st.pabe), c.scissor.x0,
                              c.scissor.y0, c.scissor.x1, c.scissor.y1, c.xyoffset.ofx / 16.0, c.xyoffset.ofy / 16.0);
        }

        // vertices
        const float ox = static_cast<float>(c.xyoffset.ofx) / 16.0f; // 12.4, com a fracao
        const float oy = static_cast<float>(c.xyoffset.ofy) / 16.0f;
        const double zs = zt ? 1.0 / zScale(c.zbuf.psm) : 0.0;
        auto zOf = [&](double z) -> float
        {
            return static_cast<float>(std::min(std::max(z * zs, 0.0), 1.0));
        };
        // caixa dos vertices desta primitiva (junta na do lote depois)
        float pyMin = 1e9f, pyMax = -1e9f, pxMin = 1e9f, pxMax = -1e9f;
        auto emit = [&](float x, float y, float z, const GSVertex &col, float a, float b, float q, float fog)
        {
            Vertex &v = verts.emplace_back(); // direto no lote, sem montar e copiar
            v.x = x;
            v.y = y;
            v.z = z;
            v.r = col.r;
            v.g = col.g;
            v.b = col.b;
            v.a = col.a;
            v.s = a;
            v.t = b;
            v.q = q;
            v.fog = fog;
            pxMin = std::min(pxMin, x);
            pyMin = std::min(pyMin, y);
            pxMax = std::max(pxMax, x);
            pyMax = std::max(pyMax, y);
        };
        auto texOf = [&](const GSVertex &v, float &a, float &b, float &q)
        {
            if (st.prim.fst)
            {
                a = static_cast<float>(v.u) / 16.0f;
                b = static_cast<float>(v.v) / 16.0f;
                q = 1.0f;
            }
            else
            {
                a = v.s;
                b = v.t;
                q = v.q;
            }
        };

        const GSVertex *vv = batch.vertices.data();
        float maxY = 0.0f;
        if (type == GS_PRIM_SPRITE)
        {
            const GSVertex &v0 = vv[0], &v1 = vv[1];
            // Como a GS: o pixel (x, y) entra quando x0 <= x < x1 (amostra no pixel inteiro, posicao com 1/16) e a
            // coordenada de textura e linear entre os dois vertices, avaliada no pixel inteiro, sem o +0.5 do centro.
            // O HUD do UN5 usa y=17.5 e v=78.9375 com o v invertido; truncando tudo para inteiro a barra de vida subia
            // meia linha e a textura escorregava uma linha (sumia o contorno escuro de cima). A copia fb0 -> fb112
            // (uv 0.5..448.5) sai igual nos dois jeitos.
            // Na resolucao interna S a cobertura usa a grade de 1/S (subpixel j amostra em j/S), como o PCSX2 com upscale:
            // presa ao pixel nativo, uma borda com fracao que anda devagar (barra de HP do awakening da Sakura, +0.06 px
            // por quadro) pulava de pixel em pixel. Em 1x e nas reducoes do bloom (conteudo nativo) fica o pixel inteiro.
            const float G = s.dstNative ? 1.0f : static_cast<float>(S);
            const float x0 = v0.x - ox, y0 = v0.y - oy, x1 = v1.x - ox, y1 = v1.y - oy;
            const int px0 = static_cast<int>(fastCeil(std::min(x0, x1) * G)), px1 = static_cast<int>(fastCeil(std::max(x0, x1) * G)) - 1;
            const int py0 = static_cast<int>(fastCeil(std::min(y0, y1) * G)), py1 = static_cast<int>(fastCeil(std::max(y0, y1) * G)) - 1;
            if (px1 < px0 || py1 < py0)
                return; // nao cobre nenhum pixel
            float u0 = 0, w0 = 0, u1 = 0, w1 = 0;
            if (st.prim.tme)
            {
                if (st.prim.fst)
                {
                    u0 = static_cast<float>(v0.u) / 16.0f;
                    w0 = static_cast<float>(v0.v) / 16.0f;
                    u1 = static_cast<float>(v1.u) / 16.0f;
                    w1 = static_cast<float>(v1.v) / 16.0f;
                }
                else
                {
                    const float q0 = std::fabs(v0.q) > 1e-8f ? v0.q : 1.0f, q1 = std::fabs(v1.q) > 1e-8f ? v1.q : 1.0f;
                    u0 = v0.s / q0 * static_cast<float>(texW);
                    w0 = v0.t / q0 * static_cast<float>(texH);
                    u1 = v1.s / q1 * static_cast<float>(texW);
                    w1 = v1.t / q1 * static_cast<float>(texH);
                }
            }
            // O quad vai da borda do primeiro ao fim do ultimo pixel coberto (o shader soma 0.5: o pixel inteiro da GS cai
            // no centro do pixel do OpenGL) e leva nos cantos o valor da reta u(p) = u0 + (p - x0) * (u1 - u0) / (x1 - x0),
            // entao a interpolacao entrega u(px) exato em cada pixel. Na resolucao interna S o shader soma 0.5/S e o
            // pixel px da GS sao os S pixels [px*S, px*S + S): as bordas ficam em px0 - 0.5/S e px1 + 1 - 0.5/S.
            const float z = zOf(v1.z);
            const float fog = v1.fog;
            const float hp = 0.5f / static_cast<float>(S);
            const float qx0 = static_cast<float>(px0) / G - hp, qx1 = static_cast<float>(px1 + 1) / G - hp;
            const float qy0 = static_cast<float>(py0) / G - hp, qy1 = static_cast<float>(py1 + 1) / G - hp;
            auto at = [](float a, float b, float p0, float p1, float p) { return a + (p - p0) * (b - a) / (p1 - p0); };
            const float cu0 = at(u0, u1, x0, x1, qx0), cu1 = at(u0, u1, x0, x1, qx1);
            const float cv0 = at(w0, w1, y0, y1, qy0), cv1 = at(w0, w1, y0, y1, qy1);
            emit(qx0, qy0, z, v1, cu0, cv0, 1.0f, fog);
            emit(qx1, qy0, z, v1, cu1, cv0, 1.0f, fog);
            emit(qx0, qy1, z, v1, cu0, cv1, 1.0f, fog);
            emit(qx1, qy0, z, v1, cu1, cv0, 1.0f, fog);
            emit(qx1, qy1, z, v1, cu1, cv1, 1.0f, fog);
            emit(qx0, qy1, z, v1, cu0, cv1, 1.0f, fog);
            maxY = fastCeil(static_cast<float>(py1 + 1) / G);
        }
        else if (type == GS_PRIM_POINT)
        {
            const GSVertex &v = vv[0];
            const float x = static_cast<float>(static_cast<int>(v.x - ox)), y = static_cast<float>(static_cast<int>(v.y - oy));
            float a, b, q;
            texOf(v, a, b, q);
            const float z = zOf(v.z);
            const float hp = 0.5f / static_cast<float>(S), lo = hp, hi = 1.0f - hp; // o pixel inteiro (ver o sprite)
            emit(x - lo, y - lo, z, v, a, b, q, v.fog);
            emit(x + hi, y - lo, z, v, a, b, q, v.fog);
            emit(x - lo, y + hi, z, v, a, b, q, v.fog);
            emit(x + hi, y - lo, z, v, a, b, q, v.fog);
            emit(x + hi, y + hi, z, v, a, b, q, v.fog);
            emit(x - lo, y + hi, z, v, a, b, q, v.fog);
            maxY = y + 1.0f;
        }
        else
        {
            const uint32_t n = s.topology == 1 ? 2u : 3u;
            for (uint32_t i = 0; i < n; ++i)
            {
                const GSVertex &v = vv[i];
                float a, b, q;
                texOf(v, a, b, q);
                emit(v.x - ox, v.y - oy, zOf(v.z), v, a, b, q, v.fog);
                maxY = std::max(maxY, v.y - oy);
            }
        }
        (void)maxY;

        // linhas que esta primitiva pode tocar: caixa dos vertices recortada pelo scissor
        bbX0 = std::min(bbX0, pxMin);
        bbY0 = std::min(bbY0, pyMin);
        bbX1 = std::max(bbX1, pxMax);
        bbY1 = std::max(bbY1, pyMax);
        const int iy0 = std::max(sy0, static_cast<int>(fastFloor(pyMin)));
        // borda de baixo exclusiva em triangulo/sprite (como na GS); linha/ponto pintam a linha do vertice. Antes +2:
        // os sprites do UN5 que vao ate y=448 com scissor 0-511 sujavam as linhas 448-449 do fb0, que ja sao paginas do
        // fb112, e todo present/textura no fb112 descia o fb0 inteiro.
        const int lastExtra = (type == GS_PRIM_POINT || type == GS_PRIM_LINE || type == GS_PRIM_LINESTRIP) ? 1 : 0;
        const int iy1 = std::min(sy1 + 1, static_cast<int>(fastCeil(pyMax)) + lastExtra);
        // colunas (com folga): onde o cpuMask deixa de valer
        const int ix0 = std::max(sx0, static_cast<int>(fastFloor(pxMin)) - 1);
        const int ix1 = std::min(sx1 + 1, static_cast<int>(fastCeil(pxMax)) + 2);
        auto markDirty = [&](Target &t)
        {
            t.rows = std::max(t.rows, rows);
            t.uploadedRows = std::max(t.uploadedRows, rows);
            if (iy1 <= iy0)
                return;
            t.drawSeq = ++drawCounter;
            if (!t.gpuDirty || t.dirtyY1 <= t.dirtyY0)
            {
                t.dirtyY0 = static_cast<uint32_t>(iy0);
                t.dirtyY1 = static_cast<uint32_t>(iy1);
                ++aliasEpoch;
                ++readGen;
            }
            else if (static_cast<uint32_t>(iy0) < t.dirtyY0 || static_cast<uint32_t>(iy1) > t.dirtyY1)
            {
                t.dirtyY0 = std::min<uint32_t>(t.dirtyY0, static_cast<uint32_t>(iy0));
                t.dirtyY1 = std::max<uint32_t>(t.dirtyY1, static_cast<uint32_t>(iy1));
                ++aliasEpoch;
                ++readGen;
            }
            t.gpuDirty = true;
            if (ix1 > ix0)
                maskClear(t, static_cast<uint32_t>(ix0), static_cast<uint32_t>(iy0), static_cast<uint32_t>(ix1), static_cast<uint32_t>(iy1));
        };
        markDirty(ct);
        ct.nativeLook = s.dstNative != 0;
        if (s.maskA)
            ct.wroteHigh = true;
        if (s.dstRead)
            flushBatch(); // cada primitiva le o destino que a anterior deixou
        if (zt && zwrite)
        {
            markDirty(*zt);
            if (zt->psm == GS_PSM_Z32)
                zt->wroteHigh = true;
        }
    }
};

// ---------------------------------------------------------------- GSGLBackend

GSGLBackend::GSGLBackend(std::unique_ptr<GSCpuBackend> memory)
    : m_memory(std::move(memory)), m_impl(std::make_unique<Impl>(*m_memory))
{
}

GSGLBackend::~GSGLBackend() = default;

bool GSGLBackend::EnabledByEnvironment()
{
    // Padrao: OpenGL. PS2_GS_RENDERER=cpu (ou sw) volta para o rasterizador de CPU.
    const char *e = std::getenv("PS2_GS_RENDERER");
    if (!e || !e[0])
        return true;
    return !((e[0] == 'c' || e[0] == 'C' || e[0] == 's' || e[0] == 'S'));
}

void GSGLBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    m_memory->Initialize(vram, vramSize);
    m_impl->vram = vram;
    m_impl->vramSize = vramSize;
    // O contexto OpenGL so nasce no primeiro desenho/present: aqui a janela do jogo ainda nao existe e o contexto nao
    // poderia dividir as texturas com ela (resolucao interna).
    if (m_impl->ok)
        m_impl->destroyAll();
}

void GSGLBackend::Reset()
{
    if (m_impl->ok)
        m_impl->destroyAll();
    m_memory->Reset();
    ++m_impl->clutGen; // o Reset zera a CLUT
}

void GSGLBackend::Submit(const GSPrimitiveBatch &batch)
{
    if (!m_impl->ensure())
    {
        m_memory->Submit(batch);
        return;
    }
    m_impl->submit(batch);
}

void GSGLBackend::SubmitMany(const GSPrimitiveBatch *batches, size_t count)
{
    if (!m_impl->ensure())
    {
        m_memory->SubmitMany(batches, count);
        return;
    }
    for (size_t i = 0; i < count; ++i)
        m_impl->submit(batches[i]);
}

void GSGLBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    if (m_impl->ensure() && tex0.cld != 0u)
        m_impl->syncClutToVram(tex0, texclut);
    m_memory->LoadClut(tex0, texclut);
    if (tex0.cld != 0u)
        ++m_impl->clutGen;
}

void GSGLBackend::BeginTransfer(const GSTransferCommand &command)
{
    if (!m_impl->ensure())
    {
        m_memory->BeginTransfer(command);
        return;
    }
    Impl &im = *m_impl;
    im.flushBatch();
    const GSBitBltBuf &bb = command.bitbltbuf;
    const uint32_t dir = command.direction & 3u;
    const PageSpan src = pageSpan(bb.sbp >> 5, bb.sbw, bb.spsm, command.trxpos.ssay + command.trxreg.rrh, command.trxpos.ssax + command.trxreg.rrw,
                                  (bb.sbp & 31u) != 0u);
    const PageSpan dst = pageSpan(bb.dbp >> 5, bb.dbw, bb.dpsm, command.trxpos.dsay + command.trxreg.rrh, command.trxpos.dsax + command.trxreg.rrw,
                                  (bb.dbp & 31u) != 0u);
    if (im.transferActive)
        im.applyPreciseXfer(~0u); // a anterior parou no meio: os blocos dela que faltavam sobem como antes
    im.transferActive = false;
    ++im.xferSerial;
    for (auto &e : im.xferPrecise)
        im.xferSpare.push_back(std::move(e));
    im.xferPrecise.clear();
    im.xferCmd = command;
    im.xferPixels = 0;
    im.xferRowsFull = 0;
    ++im.gst.xfers;
    if (Impl::syncLogOn())
    {
        std::snprintf(im.syncWhyBuf, sizeof(im.syncWhyBuf), "xfer dir%u dbp=%u dbw=%u dpsm=0x%x %ux%u em %u,%u", dir,
                      static_cast<unsigned>(bb.dbp), static_cast<unsigned>(bb.dbw), static_cast<unsigned>(bb.dpsm),
                      static_cast<unsigned>(command.trxreg.rrw), static_cast<unsigned>(command.trxreg.rrh),
                      static_cast<unsigned>(command.trxpos.dsax), static_cast<unsigned>(command.trxpos.dsay));
        im.syncWhy = im.syncWhyBuf;
    }
    if (dir == 1u || dir == 2u)
        im.syncToVram(src);
    if (dir == 0u || dir == 2u)
    {
        if (dir == 0u)
            im.syncTransferDst(command, dst); // alvos que ela reescreve por blocos inteiros ficam na GPU
        else
            im.syncToVram(dst); // o resto das linhas do alvo continua valendo
        if (dir == 2u)
            im.invalidateFromVram(dst); // copia local -> local: ja escrita no BeginTransfer do GSCpuBackend
        // host -> local: cada pedaco invalida as linhas que chegaram (xferChunk)
        im.transferPages = dst;
        im.transferActive = dir == 0u;
    }
    im.syncWhy = "?";
    m_memory->BeginTransfer(command);
}

void GSGLBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    m_memory->UploadImage(data, sizeBytes);
    if (m_impl->ok && m_impl->transferActive)
        m_impl->xferChunk(sizeBytes);
}

void GSGLBackend::Flush()
{
    if (m_impl->ok)
    {
        m_impl->flushBatch();
        glFlush();
    }
    m_memory->Flush();
}

void GSGLBackend::TextureFlush()
{
    m_memory->TextureFlush();
}

void GSGLBackend::Sync(GSSyncReason reason)
{
    if (m_impl->ok)
        m_impl->flushBatch();
    m_memory->Sync(reason);
}

PresentationFrame GSGLBackend::Present(const GSPresentationRequest &request)
{
    if (!m_impl->ensure())
        return m_memory->Present(request);
    Impl &im = *m_impl;
    im.checkScale();
    im.un5HiresPoll(); // UN5: liga/desliga o print em alta do bloqueio de UJ
    im.statsTick();
    ++im.watchPresent;
    if (im.directPresentOn())
    {
        uint32_t page = 0, fbw = 0, psm = 0, ox = 0, oy = 0, w = 0, h = 0;
        im.flushBatch();
        if (Impl::requestSource(request, page, fbw, psm, ox, oy, w, h) && im.publishSource(page, fbw, psm, ox, oy, w, h))
            return im.lastPresent; // a janela usa a imagem da GPU; a da CPU (ultima montada) so serve de reserva
    }
    const auto t0 = std::chrono::steady_clock::now();
    const double read0 = im.msRead, write0 = im.msWrite;
    const uint64_t readbacks0 = im.readbacks;
    {
        im.syncWhy = "present";
        im.flushBatch();
        // So o que pode aparecer na tela desce da GPU: os buffers de exibicao (e a fonte preferida).
        auto syncDisplay = [&](uint64_t dispfb)
        {
            const uint32_t fbp = static_cast<uint32_t>(dispfb & 0x1FFu);
            const uint32_t fbw = static_cast<uint32_t>((dispfb >> 9) & 0x3Fu);
            const uint32_t psm = static_cast<uint32_t>((dispfb >> 15) & 0x1Fu);
            im.syncToVram(pageSpan(fbp, fbw, psm, 512u, 0u, false));
        };
        if (request.pmode & 1u)
            syncDisplay(request.dispfb1);
        if (request.pmode & 2u)
            syncDisplay(request.dispfb2);
        if (!(request.pmode & 3u))
            syncDisplay(request.dispfb1);
        if (request.hasPreferredSource)
            im.syncToVram(pageSpan(request.preferredSource.fbp, request.preferredSource.fbw, request.preferredSource.psm, 512u, 0u, false));
        im.syncWhy = "?";
    }
    const auto t1 = std::chrono::steady_clock::now();
    // Nada novo para a tela (o host pede a cada vsync e a luta do UN5 desenha a cada 2): o pedido e as paginas que o
    // present pode ler (buffers de exibicao, fonte preferida, FRAMEs dos contextos) nao mudaram desde o anterior ->
    // a mesma imagem, sem refazer a conversao na CPU (~4 ms). Toda escrita na VRAM passa por bumpPages.
    static const bool s_fieldBob = [] { const char *e = std::getenv("PS2_GS_FIELD_BOB"); return e && e[0] == '1'; }();
    uint64_t key = 0x9e5ull;
    for (const uint64_t v : {request.pmode, request.smode2, request.dispfb1, request.display1, request.dispfb2, request.display2, request.bgcolor,
                             static_cast<uint64_t>(request.preferredDestFbp), static_cast<uint64_t>(request.hasPreferredSource ? 1u : 0u),
                             s_fieldBob ? (request.vsyncTick & 1ull) : 0ull})
        key = hashMix(key, v);
    auto hashSpan = [&](const PageSpan &span)
    {
        key = hashMix(key, (static_cast<uint64_t>(span.first) << 32) | span.last);
        for (uint32_t p = span.first; p < span.last && p < span.first + kPages; ++p)
            key = hashMix(key, im.pageGen[p % kPages]);
    };
    // as mesmas 512 linhas que o syncToVram acima desce
    auto hashFrame = [&](uint32_t fbp, uint32_t fbw, uint32_t psm)
    {
        key = hashMix(key, (static_cast<uint64_t>(fbp) << 32) | (static_cast<uint64_t>(fbw) << 8) | psm);
        hashSpan(pageSpan(fbp, fbw, psm, 512u, 0u, false));
    };
    hashFrame(static_cast<uint32_t>(request.dispfb1 & 0x1FFu), static_cast<uint32_t>((request.dispfb1 >> 9) & 0x3Fu),
              static_cast<uint32_t>((request.dispfb1 >> 15) & 0x1Fu));
    hashFrame(static_cast<uint32_t>(request.dispfb2 & 0x1FFu), static_cast<uint32_t>((request.dispfb2 >> 9) & 0x3Fu),
              static_cast<uint32_t>((request.dispfb2 >> 15) & 0x1Fu));
    if (request.hasPreferredSource)
    {
        // fbp da fonte preferida: o present da CPU le em blocos; o syncToVram acima trata como paginas. As duas.
        hashFrame(request.preferredSource.fbp, request.preferredSource.fbw, request.preferredSource.psm);
        hashFrame(request.preferredSource.fbp >> 5, request.preferredSource.fbw, request.preferredSource.psm);
    }
    // um buffer de exibicao 0 todo preto faz o present da CPU procurar a imagem nos FRAMEs dos contextos
    if (((request.pmode & 1u) && (request.dispfb1 & 0x1FFu) == 0u) || ((request.pmode & 2u) && (request.dispfb2 & 0x1FFu) == 0u))
        for (const GSFrameReg &cf : request.contextFrames)
            hashFrame(cf.fbp, cf.fbw, cf.psm);
    const bool cached = im.hasLastPresent && key == im.lastPresentKey;
    PresentationFrame frame;
    if (cached)
        frame = im.lastPresent;
    else
    {
        frame = m_memory->Present(request);
        im.lastPresent = frame;
        im.lastPresentKey = key;
        // Os FRAMEs dos contextos so entram quando o buffer de exibicao 0 sai todo preto (a imagem vem de outro lugar):
        // ai nao guarda (eles fora da chave).
        im.hasLastPresent = frame.usedPreferred || frame.sourceFbp == frame.displayFbp;
        im.publishGpuFrame(request, frame);
    }
    {
        // [diag] PS2_GL_SYNCLOG=1: a cada 5 s, presents com desenho novo no buffer de exibicao (quadros que chegam na tela),
        // o maior intervalo, em presents (vsyncs), sem quadro novo (1 = ritmo certo a 25 fps em PAL) e o custo medio de
        // cada present: espera da GPU (glReadPixels), escrita na VRAM e conversao para a tela na CPU.
        static const bool s_tela = std::getenv("PS2_GL_SYNCLOG") != nullptr;
        if (s_tela)
        {
            static uint32_t s_presents = 0, s_new = 0, s_gap = 0, s_maxGap = 0, s_cached = 0;
            static uint32_t s_gapHist[5] = {};
            s_cached += cached ? 1u : 0u;
            static double s_msSync = 0.0, s_msCpu = 0.0, s_msRead = 0.0, s_msWrite = 0.0;
            static auto s_t0 = std::chrono::steady_clock::now();
            const auto t2 = std::chrono::steady_clock::now();
            s_msSync += std::chrono::duration<double, std::milli>(t1 - t0).count();
            s_msCpu += std::chrono::duration<double, std::milli>(t2 - t1).count();
            s_msRead += im.msRead - read0;
            s_msWrite += im.msWrite - write0;
            ++s_presents;
            if (im.readbacks != readbacks0)
            {
                ++s_new;
                s_maxGap = std::max(s_maxGap, s_gap);
                ++s_gapHist[std::min<uint32_t>(s_gap, 4u)];
                s_gap = 0;
            }
            else
                ++s_gap;
            const auto now = std::chrono::steady_clock::now();
            const double secs = std::chrono::duration<double>(now - s_t0).count();
            if (secs >= 5.0)
            {
                const double n = std::max<uint32_t>(s_presents, 1u);
                std::fprintf(stderr, "[GL tela] %.1f quadros novos/s em %.1f presents/s; presents sem quadro novo entre dois quadros: "
                             "0:%u 1:%u 2:%u 3:%u 4+:%u (maior %u) | por present: descida %.2f ms (GPU %.2f, VRAM %.2f), tela %.2f ms, "
                             "repetidos %u, pmode=0x%llx dispfb1=0x%llx display1=0x%llx dispfb2=0x%llx display2=0x%llx bg=0x%llx "
                             "pref=%d(%u,%u,0x%x->%u) %ux%u fonte=%u\n",
                             s_new / secs, s_presents / secs, s_gapHist[0], s_gapHist[1], s_gapHist[2], s_gapHist[3], s_gapHist[4], s_maxGap,
                             s_msSync / n, s_msRead / n, s_msWrite / n, s_msCpu / n, s_cached, static_cast<unsigned long long>(request.pmode),
                             static_cast<unsigned long long>(request.dispfb1), static_cast<unsigned long long>(request.display1),
                             static_cast<unsigned long long>(request.dispfb2), static_cast<unsigned long long>(request.display2),
                             static_cast<unsigned long long>(request.bgcolor), request.hasPreferredSource ? 1 : 0,
                             static_cast<unsigned>(request.preferredSource.fbp), static_cast<unsigned>(request.preferredSource.fbw),
                             static_cast<unsigned>(request.preferredSource.psm), static_cast<unsigned>(request.preferredDestFbp), frame.width,
                             frame.height, static_cast<unsigned>(frame.sourceFbp));
                s_presents = s_new = s_maxGap = s_cached = 0;
                std::fill(std::begin(s_gapHist), std::end(s_gapHist), 0u);
                s_msSync = s_msCpu = s_msRead = s_msWrite = 0.0;
                s_t0 = now;
            }
        }
    }
    return frame;
}

bool GSGLBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    if (m_impl->ensure())
    {
        Impl &im = *m_impl;
        const PageSpan span = pageSpan(context.frame.fbp, context.frame.fbw, context.frame.psm, kTargetH, 0u, false);
        im.flushBatch();
        im.syncToVram(span);
        const bool r = m_memory->ClearFramebuffer(context, rgba);
        im.invalidateFromVram(span);
        return r;
    }
    return m_memory->ClearFramebuffer(context, rgba);
}

uint32_t GSGLBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    if (m_impl->ok)
        m_impl->un5HiresPoll(); // pedido do print em alta (chamada sincrona na thread da GS)
    return m_memory->ConsumeLocalToHostBytes(dst, maxBytes);
}

uint32_t GSGLBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    if (m_impl->ok)
        m_impl->syncAllToVram();
    return m_memory->ReadVram(psm, base, bw, x, y);
}

void GSGLBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    if (m_impl->ok)
    {
        const PageSpan span = pageSpan(base >> 5, bw, psm, y + 1u, x + 1u, (base & 31u) != 0u);
        m_impl->flushBatch();
        m_impl->syncToVram(span);
        m_memory->WriteVram(psm, base, bw, x, y, value);
        m_impl->invalidateFromVram(span);
        return;
    }
    m_memory->WriteVram(psm, base, bw, x, y, value);
}

void GSGLBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    if (m_impl->ok)
        m_impl->syncAllToVram();
    m_memory->SnapshotVram(out);
}

GSTransferSnapshot GSGLBackend::GetTransferSnapshot() const
{
    return m_memory->GetTransferSnapshot();
}

// ---------------------------------------------------------------- janela (thread principal), ps2_video_settings.h
void ps2GpuPresentInitHost()
{
#if defined(_WIN32)
    const char *e = std::getenv("PS2_GL_SHARE");
    if (e && e[0] == '0')
        return;
    HGLRC host = wglGetCurrentContext();
    HDC hdc = wglGetCurrentDC();
    if (!host || !hdc)
        return;
    auto createAttribs = reinterpret_cast<CreateAttribsFn>(wglGetProcAddress("wglCreateContextAttribsARB"));
    if (!createAttribs)
        return;
    const int attribs[] = {0x2091 /*MAJOR*/, 3, 0x2092 /*MINOR*/, 3, 0x9126 /*PROFILE_MASK*/, 1 /*CORE*/, 0};
    HGLRC rc = createAttribs(hdc, host, attribs);
    if (!rc)
    {
        std::fprintf(stderr, "[GS gl] nao consegui um contexto compartilhado com a janela (erro %lu): resolucao interna so a nativa\n",
                     GetLastError());
        return;
    }
    GpuPresentShared &g = gpuShared();
    std::lock_guard<std::mutex> lock(g.m);
    g.rc = rc;
    g.pf = GetPixelFormat(hdc);
    DescribePixelFormat(hdc, g.pf, sizeof(g.pfd), &g.pfd);
#endif
}

bool ps2GpuPresentAcquire(unsigned &tex, int &width, int &height)
{
#if defined(_WIN32)
    GpuPresentShared &g = gpuShared();
    GLsync wait = nullptr;
    {
        std::lock_guard<std::mutex> lock(g.m);
        if (!g.shared || g.published < 0)
            return false;
        GpuPresentShared::Slot &s = g.slots[g.published];
        g.held = g.published;
        tex = s.tex;
        width = s.w;
        height = s.h;
        wait = s.ready;
        s.ready = nullptr;
    }
    if (wait)
    {
        glWaitSync(wait, 0, GL_TIMEOUT_IGNORED);
        glDeleteSync(wait);
    }
    return true;
#else
    (void)tex;
    (void)width;
    (void)height;
    return false;
#endif
}

void ps2GpuPresentRelease()
{
#if defined(_WIN32)
    GpuPresentShared &g = gpuShared();
    {
        std::lock_guard<std::mutex> lock(g.m);
        if (g.held < 0)
            return;
    }
    GLsync done = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();
    GLsync old = nullptr;
    {
        std::lock_guard<std::mutex> lock(g.m);
        GpuPresentShared::Slot &s = g.slots[g.held];
        old = s.done;
        s.done = done;
        g.held = -1;
    }
    if (old)
        glDeleteSync(old);
#endif
}
