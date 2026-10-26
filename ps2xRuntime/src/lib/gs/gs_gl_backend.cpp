#include "runtime/gs/gs_gl_backend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_trace.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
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
    constexpr GLenum GL_UNSIGNED_BYTE = 0x1401;
    constexpr GLenum GL_FLOAT = 0x1406;
    constexpr GLenum GL_DEPTH_COMPONENT = 0x1902;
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
    constexpr GLenum GL_CLAMP_TO_EDGE = 0x812F;
    constexpr GLenum GL_TEXTURE_MAX_LEVEL = 0x813D;
    constexpr GLenum GL_TEXTURE0 = 0x84C0;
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

#define PS2GL_FUNCS(X)                                                                                                  \
    X(GLenum, glGetError, (void))                                                                                        \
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
    X(void, glFlush, (void))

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

    // Contexto OpenGL 3.3 core numa janela invisivel, criado na thread que vai usa-lo.
    struct GlContext
    {
        HWND hwnd = nullptr;
        HDC dc = nullptr;
        HGLRC rc = nullptr;

        bool create()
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
            using CreateAttribsFn = HGLRC(WINAPI *)(HDC, HGLRC, const int *);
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
            if (hwnd)
            {
                if (dc)
                    ReleaseDC(hwnd, dc);
                DestroyWindow(hwnd);
            }
        }
    };
#else
    void *glProc(const char *) { return nullptr; }
    struct GlContext
    {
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
noperspective out vec4 v_col;
flat out vec4 v_colFlat;
noperspective out vec3 v_tex;
noperspective out float v_fog;
noperspective out float v_z;
void main()
{
    // A GS amostra no pixel inteiro; o OpenGL no centro (+0.5).
    vec2 p = (a_pos.xy + vec2(0.5)) / u_targetSize * 2.0 - 1.0;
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
uniform int u_tfx;
uniform int u_tcc;
uniform ivec2 u_texSize;
uniform ivec2 u_texOrigin; // alvo usado como textura: linha/coluna de inicio
uniform ivec2 u_wrap;
uniform ivec4 u_region;    // minU, maxU, minV, maxV
uniform int u_texaMode;    // 0 = textura ja em RGBA, 1 = CT24 (TEXA), 2 = CT16 (TEXA)
uniform ivec3 u_texa;      // ta0, ta1, aem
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

int wrapc(int c, int size, int mode, int mn, int mx)
{
    if (mode == 0) return c & (size - 1);
    if (mode == 1) return clamp(c, 0, size - 1);
    if (mode == 2) return clamp(c, mn, mx);
    return (c & mn) | mx;
}

vec4 texel(int u, int v)
{
    u = wrapc(u, u_texSize.x, u_wrap.x, u_region.x, u_region.y);
    v = wrapc(v, u_texSize.y, u_wrap.y, u_region.z, u_region.w);
    vec4 t = floor(texelFetch(u_tex, ivec2(u, v) + u_texOrigin, 0) * 255.0 + 0.5);
    bool black = (t.r + t.g + t.b) == 0.0;
    if (u_texaMode == 1)
        t.a = (u_texa.z != 0 && black) ? 0.0 : float(u_texa.x);
    else if (u_texaMode == 2)
        t.a = (t.a >= 128.0) ? float(u_texa.y) : ((u_texa.z != 0 && black) ? 0.0 : float(u_texa.x));
    return t;
}

vec4 sampleTex()
{
    float uf;
    float vf;
    if (u_coordMode == 0)
    {
        uf = v_tex.x;
        vf = v_tex.y;
    }
    else
    {
        float q = abs(v_tex.z) > 1e-8 ? v_tex.z : 1.0;
        uf = v_tex.x / q * float(u_texSize.x);
        vf = v_tex.y / q * float(u_texSize.y);
    }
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
    vec4 vc = floor(u_iip != 0 ? v_col : v_colFlat);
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
        float f = floor(v_fog);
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

    GLuint compileShader(GLenum type, const char *src)
    {
        const GLuint s = glCreateShader(type);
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
        int32_t texaMode, ta0, ta1, aem;
        int32_t iip;
        int32_t ate, atst, aref, afail;
        int32_t fge, fogR, fogG, fogB;
        int32_t fba;
        int32_t abe, shaderBlend, blendFix, fix, pabe;
        GLenum eq, src, dst;
        int32_t zte, ztst, zwrite;
        int32_t maskR, maskG, maskB, maskA;
        int32_t fb16;
        int32_t sx0, sy0, sx1, sy1;
    };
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
        GLint targetSize, tex, tme, iip, coordMode, linear, tfx, tcc, texSize, texOrigin, wrap, region, texaMode, texa, ate, atst,
            aref, afailPass, fge, fogCol, fba, shaderBlend, blendFix, fix, pabe, fb16;
    } u{};

    struct Target
    {
        uint32_t fbp = 0, fbw = 0, psm = 0;
        bool depth = false;
        GLuint tex = 0;
        uint32_t rows = 0;         // linhas desenhadas (o que volta para a VRAM)
        uint32_t uploadedRows = 0; // linhas iguais a VRAM depois da ultima subida
        bool gpuDirty = false;     // a GPU tem desenho que a VRAM nao tem
        uint32_t dirtyY0 = 0, dirtyY1 = 0; // linhas desenhadas desde a ultima descida (caixa das primitivas)
        bool stale = true;         // alvo novo: sobe inteiro da VRAM antes de usar
        uint32_t staleY0 = 0, staleY1 = 0; // linhas que a CPU reescreveu na VRAM: sobem de novo antes de usar
        uint64_t drawSeq = 0;      // ordem do ultimo desenho (entre alvos que dividem paginas, o mais novo vale)
        uint64_t aliasEpoch = ~0ull; // aliasEpoch da ultima verificacao de alvos sobrepostos
        uint32_t aliasRows = 0;
    };
    uint64_t drawCounter = 0;
    uint64_t aliasEpoch = 0; // muda quando o conjunto de linhas sujas de algum alvo cresce
    std::map<uint64_t, Target> targets; // (fbp << 1) | depth
    std::map<uint64_t, GLuint> fbos;    // (color << 32) | depth
    GLuint scratchTex = 0;

    std::array<uint32_t, kPages> pageGen{};
    PageSpan transferPages{};
    bool transferActive = false;

    struct TexEntry
    {
        GLuint tex = 0;
        uint64_t lastUse = 0;
    };
    std::unordered_map<uint64_t, TexEntry> texByContent;
    struct TexFast
    {
        uint64_t genHash = 0;
        uint64_t content = 0;
    };
    std::unordered_map<uint64_t, TexFast> texFast;
    uint64_t useSerial = 0;
    std::vector<uint32_t> scratch;

    GlDrawState cur{};
    bool hasCur = false;
    std::vector<Vertex> verts;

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
        const GLuint vs = compileShader(GL_VERTEX_SHADER, kVertexShader);
        const GLuint fs = compileShader(GL_FRAGMENT_SHADER, kFragmentShader);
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
#undef PS2GL_UNIFORM
        glUniform1i(u.tex, 0);
        glUniform2f(u.targetSize, static_cast<float>(kTargetW), static_cast<float>(kTargetH));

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
        scratchTex = newTexture(false);
        const GLenum err = glGetError();
        if (err != GL_NO_ERROR)
            std::fprintf(stderr, "[GS gl] erro OpenGL 0x%x na inicializacao\n", err);
        std::fprintf(stderr, "[GS gl] desenhando pela GPU (PS2_GS_RENDERER=cpu volta para a CPU)\n");
        return ok = true;
    }

    GLuint newTexture(bool depth)
    {
        GLuint t = 0;
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D, t);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        if (depth)
            glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, kTargetW, kTargetH, 0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
        else
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kTargetW, kTargetH, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        return t;
    }

    void destroyAll()
    {
        if (!ok)
            return;
        flushBatch();
        for (auto &kv : targets)
            glDeleteTextures(1, &kv.second.tex);
        targets.clear();
        for (auto &kv : fbos)
            glDeleteFramebuffers(1, &kv.second);
        fbos.clear();
        for (auto &kv : texByContent)
            glDeleteTextures(1, &kv.second.tex);
        texByContent.clear();
        texFast.clear();
        pageGen.fill(0u);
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
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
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

    // GPU -> VRAM
    void download(Target &t)
    {
        const uint32_t y0 = t.dirtyY0, y1 = std::min<uint32_t>(t.dirtyY1, kTargetH);
        if (!t.gpuDirty || y1 <= y0)
        {
            t.gpuDirty = false;
            t.dirtyY0 = t.dirtyY1 = 0u;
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
            // so Z (sem cor): FBO com o scratch de cor so para poder ler
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fboFor(scratchTex, t.tex));
            std::vector<float> zf(static_cast<size_t>(w) * h);
            glReadPixels(0, static_cast<GLint>(y0), static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_DEPTH_COMPONENT, GL_FLOAT, zf.data());
            const double sc = zScale(t.psm);
            for (size_t i = 0; i < zf.size(); ++i)
                scratch[i] = static_cast<uint32_t>(std::min(static_cast<double>(zf[i]) * sc + 0.5, sc - 1.0));
        }
        else
        {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fboFor(t.tex, 0));
            glReadPixels(0, static_cast<GLint>(y0), static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_RGBA, GL_UNSIGNED_BYTE, scratch.data());
            if (is16(t.psm))
                for (uint32_t &c : scratch)
                    c = ((c >> 3) & 0x1Fu) | (((c >> 11) & 0x1Fu) << 5) | (((c >> 19) & 0x1Fu) << 10) | ((c & 0x80000000u) ? 0x8000u : 0u);
        }
        mem.WriteVramRect(t.psm, t.fbp * 32u, std::max<uint32_t>(t.fbw, 1u), 0u, y0, w, h, scratch.data());
        bumpPages(written);
        t.gpuDirty = false;
        t.dirtyY0 = t.dirtyY1 = 0u;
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
            if (o.depth != t.depth && o.gpuDirty && o.drawSeq > t.drawSeq && dirtySpanOf(o).overlaps(span))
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
        const uint32_t w = std::min<uint32_t>(std::max<uint32_t>(t.fbw, 1u) * 64u, kTargetW);
        const uint32_t h = y1 - y0;
        scratch.resize(static_cast<size_t>(w) * h);
        mem.ReadVramRect(t.psm, t.fbp * 32u, std::max<uint32_t>(t.fbw, 1u), 0u, y0, w, h, scratch.data());
        glBindTexture(GL_TEXTURE_2D, t.tex);
        if (t.depth)
        {
            const double sc = zScale(t.psm);
            std::vector<float> zf(scratch.size());
            for (size_t i = 0; i < zf.size(); ++i)
                zf[i] = static_cast<float>(static_cast<double>(scratch[i]) / sc);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, static_cast<GLint>(y0), static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_DEPTH_COMPONENT, GL_FLOAT,
                            zf.data());
        }
        else
        {
            if (is16(t.psm))
                for (uint32_t &c : scratch)
                {
                    const uint32_t r = c & 31u, g = (c >> 5) & 31u, b = (c >> 10) & 31u;
                    c = ((r << 3) | (r >> 2)) | (((g << 3) | (g >> 2)) << 8) | (((b << 3) | (b >> 2)) << 16) | ((c & 0x8000u) ? 0x80000000u : 0u);
                }
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, static_cast<GLint>(y0), static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_RGBA, GL_UNSIGNED_BYTE,
                            scratch.data());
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
        auto it = targets.find(key);
        if (it != targets.end())
        {
            Target &t = it->second;
            if (t.fbw == fbw && (depth ? t.psm == psm : is16(t.psm) == is16(psm)))
            {
                t.psm = psm;
                return t;
            }
            // Mesmo endereco com outro formato/largura: o que a GPU tinha vai para a VRAM e o alvo recomeca.
            download(t);
            glDeleteTextures(1, &t.tex);
            for (auto f = fbos.begin(); f != fbos.end();)
            {
                if ((f->first >> 32) == t.tex || (f->first & 0xFFFFFFFFull) == t.tex)
                {
                    glDeleteFramebuffers(1, &f->second);
                    f = fbos.erase(f);
                }
                else
                    ++f;
            }
            targets.erase(it);
        }
        if (fbw * 64u > static_cast<uint32_t>(kTargetW))
            GsTrace::note("gl-alvo-largo", "GL: alvo fbp=%u com fbw=%u (> %d pixels): cortado", fbp, fbw, kTargetW);
        Target t;
        t.fbp = fbp;
        t.fbw = fbw;
        t.psm = psm;
        t.depth = depth;
        t.tex = newTexture(depth);
        return targets.emplace(key, t).first->second;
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

    // ------------------------------------------------------------ texturas
    struct TexBind
    {
        GLuint tex = 0;
        int ox = 0, oy = 0, texaMode = 0;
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

    bool targetAsTexture(const GSPrimitiveBatch &batch, const Target *drawTarget, TexBind &out)
    {
        const GSDrawState &st = batch.state;
        const GSTex0Reg &tx = st.context.tex0;
        const uint32_t psm = tx.psm;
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
                // le e escreve o mesmo alvo: copia antes (o OpenGL nao define o resultado)
                flushBatch();
                glBindFramebuffer(GL_READ_FRAMEBUFFER, fboFor(t.tex, 0));
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fboFor(scratchTex, 0));
                glDisable(GL_SCISSOR_TEST);
                glBlitFramebuffer(0, 0, kTargetW, kTargetH, 0, 0, kTargetW, kTargetH, GL_COLOR_BUFFER_BIT, GL_NEAREST);
                tex = scratchTex;
            }
            out.tex = tex;
            out.ox = 0;
            out.oy = static_cast<int>(oy);
            out.texaMode = psm == GS_PSM_CT24 ? 1 : (is16(psm) ? 2 : 0);
            return true;
        }
        return false;
    }

    GLuint decodedTexture(const GSDrawState &st, uint32_t w, uint32_t h)
    {
        const GSTex0Reg &tx = st.context.tex0;
        const PsmGeom g = psmGeom(tx.psm);
        const PageSpan span = pageSpan(tx.tbp0 >> 5, tx.tbw, tx.psm, h, w, (tx.tbp0 & 31u) != 0u);
        std::snprintf(syncWhyBuf, sizeof(syncWhyBuf), "textura tbp=%u tbw=%u psm=0x%x %ux%u", static_cast<unsigned>(tx.tbp0),
                      static_cast<unsigned>(tx.tbw), static_cast<unsigned>(tx.psm), w, h);
        syncWhy = syncWhyBuf;
        syncToVram(span); // textura em cima de algo que a GPU desenhou: desce primeiro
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
            const auto &clut = mem.ClutBuffer();
            key = hashBytes(reinterpret_cast<const uint8_t *>(clut.data()), clut.size() * sizeof(uint16_t), key);
        }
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
            it->second.lastUse = useSerial;
            return it->second.tex;
        }

        if (texByContent.size() >= 2048u)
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
                texByContent.erase(e);
            }
        }

        scratch.resize(static_cast<size_t>(w) * h);
        mem.DecodeTextureRgba(st, w, h, scratch.data());
        GLuint t = 0;
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D, t);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(w), static_cast<GLsizei>(h), 0, GL_RGBA, GL_UNSIGNED_BYTE, scratch.data());
        texByContent.emplace(content, TexEntry{t, useSerial});
        return t;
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

    // ------------------------------------------------------------ desenho
    void flushBatch()
    {
        if (!hasCur || verts.empty())
        {
            verts.clear();
            return;
        }
        const GlDrawState &s = cur;
        glBindFramebuffer(GL_FRAMEBUFFER, fboFor(s.colorTex, s.depthTex));
        glViewport(0, 0, kTargetW, kTargetH);
        glEnable(GL_SCISSOR_TEST);
        glScissor(s.sx0, s.sy0, std::max(0, s.sx1 - s.sx0 + 1), std::max(0, s.sy1 - s.sy0 + 1));
        glUseProgram(program);
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        const size_t bytes = verts.size() * sizeof(Vertex);
        if (bytes > vboBytes)
        {
            vboBytes = std::max<size_t>(bytes, 1u << 20);
            glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(vboBytes), nullptr, GL_STREAM_DRAW);
        }
        else
            glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(vboBytes), nullptr, GL_STREAM_DRAW); // orfao
        glBufferSubData(GL_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(bytes), verts.data());

        glBindTexture(GL_TEXTURE_2D, s.tme ? s.tex : 0u);
        glUniform1i(u.tme, s.tme);
        glUniform1i(u.iip, s.iip);
        glUniform1i(u.coordMode, s.coordMode);
        glUniform1i(u.linear, s.linear);
        glUniform1i(u.tfx, s.tfx);
        glUniform1i(u.tcc, s.tcc);
        glUniform2i(u.texSize, s.texW, s.texH);
        glUniform2i(u.texOrigin, s.texOx, s.texOy);
        glUniform2i(u.wrap, s.wrapU, s.wrapV);
        glUniform4i(u.region, s.minU, s.maxU, s.minV, s.maxV);
        glUniform1i(u.texaMode, s.texaMode);
        glUniform3i(u.texa, s.ta0, s.ta1, s.aem);
        glUniform1i(u.ate, s.ate);
        glUniform1i(u.atst, s.atst);
        glUniform1i(u.aref, s.aref);
        glUniform1i(u.fge, s.fge);
        glUniform3f(u.fogCol, static_cast<float>(s.fogR), static_cast<float>(s.fogG), static_cast<float>(s.fogB));
        glUniform1i(u.fba, s.fba);
        glUniform1i(u.shaderBlend, s.shaderBlend);
        glUniform1i(u.blendFix, s.blendFix);
        glUniform1f(u.fix, static_cast<float>(s.fix));
        glUniform1i(u.pabe, s.pabe);
        glUniform1i(u.fb16, s.fb16);

        if (s.abe)
        {
            glEnable(GL_BLEND);
            glBlendEquationSeparate(s.eq, GL_FUNC_ADD);
            glBlendFuncSeparate(s.src, s.dst, GL_ONE, GL_ZERO);
        }
        else
            glDisable(GL_BLEND);

        if (s.zte)
        {
            glEnable(GL_DEPTH_TEST);
            static const GLenum kZ[4] = {GL_NEVER, GL_ALWAYS, GL_GEQUAL, GL_GREATER};
            glDepthFunc(kZ[s.ztst & 3]);
        }
        else
            glDisable(GL_DEPTH_TEST);

        const GLenum mode = s.topology == 1 ? GL_LINES : GL_TRIANGLES;
        const GLsizei count = static_cast<GLsizei>(verts.size());
        auto pass = [&](int afailPass, bool r, bool g, bool b, bool a, bool z)
        {
            glUniform1i(u.afailPass, afailPass);
            glColorMask(r, g, b, a);
            glDepthMask(z ? 1 : 0);
            glDrawArrays(mode, 0, count);
        };
        const bool mr = s.maskR != 0, mg = s.maskG != 0, mb = s.maskB != 0, ma = s.maskA != 0;
        const bool zw = s.zte && s.zwrite;
        if (!s.ate || s.atst == 1)
            pass(0, mr, mg, mb, ma, zw);
        else
        {
            if (s.atst != 0)
                pass(0, mr, mg, mb, ma, zw);
            switch (s.afail)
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
        verts.clear();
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
        Target *zt = nullptr;
        if (zte && (ztst >= 2u || zwrite))
        {
            zt = &target(c.zbuf.zbp, c.frame.fbw, c.zbuf.psm, true);
            prepare(*zt, rows);
        }

        GlDrawState s;
        std::memset(&s, 0, sizeof(s));
        s.colorTex = ct.tex;
        s.depthTex = zt ? zt->tex : 0u;
        s.topology = (type == GS_PRIM_LINE || type == GS_PRIM_LINESTRIP) ? 1 : 0;
        s.iip = st.prim.iip ? 1 : 0;
        s.sx0 = sx0;
        s.sy0 = sy0;
        s.sx1 = sx1;
        s.sy1 = sy1;

        const uint32_t texW = 1u << std::min<uint32_t>(c.tex0.tw, 10u);
        const uint32_t texH = 1u << std::min<uint32_t>(c.tex0.th, 10u);
        if (st.prim.tme)
        {
            TexBind tb;
            if (!targetAsTexture(batch, &ct, tb))
            {
                tb.tex = decodedTexture(st, texW, texH);
                tb.ox = tb.oy = 0;
                tb.texaMode = 0;
            }
            s.tme = 1;
            s.tex = tb.tex;
            s.texOx = tb.ox;
            s.texOy = tb.oy;
            s.texaMode = tb.texaMode;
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
            const BlendCfg bc = blendConfig(asel, bsel, csel, dsel);
            if (bc.approx || csel == 1u)
                GsTrace::note("gl-blend-aprox", "GL: mistura ALPHA=0x%02x aproximada (A=%u B=%u C=%u D=%u)", static_cast<unsigned>(al & 0xFFu), asel, bsel,
                              csel, dsel);
            s.abe = 1;
            s.shaderBlend = bc.shaderBlend;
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
        s.maskA = c.frame.psm == GS_PSM_CT24 ? 0 : chan(24);
        if (!((st.colclamp & 1u) != 0u))
            GsTrace::note("gl-colclamp", "GL: COLCLAMP=0 (cor da a volta) desenhado com saturacao");

        if (!hasCur || std::memcmp(&s, &cur, sizeof(s)) != 0)
        {
            flushBatch();
            cur = s;
            hasCur = true;
        }

        // vertices
        const float ox = static_cast<float>(c.xyoffset.ofx) / 16.0f; // 12.4, com a fracao
        const float oy = static_cast<float>(c.xyoffset.ofy) / 16.0f;
        const double zs = zt ? 1.0 / zScale(c.zbuf.psm) : 0.0;
        auto zOf = [&](double z) -> float
        {
            return static_cast<float>(std::min(std::max(z * zs, 0.0), 1.0));
        };
        auto emit = [&](float x, float y, float z, const GSVertex &col, float a, float b, float q, float fog)
        {
            Vertex v;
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
            verts.push_back(v);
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
        const size_t firstVert = verts.size();
        float maxY = 0.0f;
        if (type == GS_PRIM_SPRITE)
        {
            const GSVertex &v0 = vv[0], &v1 = vv[1];
            // Como a GS: o pixel (x, y) entra quando x0 <= x < x1 (amostra no pixel inteiro, posicao com 1/16) e a
            // coordenada de textura e linear entre os dois vertices, avaliada no pixel inteiro, sem o +0.5 do centro.
            // O HUD do UN5 usa y=17.5 e v=78.9375 com o v invertido; truncando tudo para inteiro a barra de vida subia
            // meia linha e a textura escorregava uma linha (sumia o contorno escuro de cima). A copia fb0 -> fb112
            // (uv 0.5..448.5) sai igual nos dois jeitos.
            const float x0 = v0.x - ox, y0 = v0.y - oy, x1 = v1.x - ox, y1 = v1.y - oy;
            const int px0 = static_cast<int>(std::ceil(std::min(x0, x1))), px1 = static_cast<int>(std::ceil(std::max(x0, x1))) - 1;
            const int py0 = static_cast<int>(std::ceil(std::min(y0, y1))), py1 = static_cast<int>(std::ceil(std::max(y0, y1))) - 1;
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
            // entao a interpolacao entrega u(px) exato em cada pixel.
            const float z = zOf(v1.z);
            const float fog = v1.fog;
            const float qx0 = static_cast<float>(px0) - 0.5f, qx1 = static_cast<float>(px1) + 0.5f;
            const float qy0 = static_cast<float>(py0) - 0.5f, qy1 = static_cast<float>(py1) + 0.5f;
            auto at = [](float a, float b, float p0, float p1, float p) { return a + (p - p0) * (b - a) / (p1 - p0); };
            const float cu0 = at(u0, u1, x0, x1, qx0), cu1 = at(u0, u1, x0, x1, qx1);
            const float cv0 = at(w0, w1, y0, y1, qy0), cv1 = at(w0, w1, y0, y1, qy1);
            emit(qx0, qy0, z, v1, cu0, cv0, 1.0f, fog);
            emit(qx1, qy0, z, v1, cu1, cv0, 1.0f, fog);
            emit(qx0, qy1, z, v1, cu0, cv1, 1.0f, fog);
            emit(qx1, qy0, z, v1, cu1, cv0, 1.0f, fog);
            emit(qx1, qy1, z, v1, cu1, cv1, 1.0f, fog);
            emit(qx0, qy1, z, v1, cu0, cv1, 1.0f, fog);
            maxY = static_cast<float>(py1 + 1);
        }
        else if (type == GS_PRIM_POINT)
        {
            const GSVertex &v = vv[0];
            const float x = static_cast<float>(static_cast<int>(v.x - ox)), y = static_cast<float>(static_cast<int>(v.y - oy));
            float a, b, q;
            texOf(v, a, b, q);
            const float z = zOf(v.z);
            emit(x - 0.5f, y - 0.5f, z, v, a, b, q, v.fog);
            emit(x + 0.5f, y - 0.5f, z, v, a, b, q, v.fog);
            emit(x - 0.5f, y + 0.5f, z, v, a, b, q, v.fog);
            emit(x + 0.5f, y - 0.5f, z, v, a, b, q, v.fog);
            emit(x + 0.5f, y + 0.5f, z, v, a, b, q, v.fog);
            emit(x - 0.5f, y + 0.5f, z, v, a, b, q, v.fog);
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
        float pyMin = 1e9f, pyMax = -1e9f;
        for (size_t i = firstVert; i < verts.size(); ++i)
        {
            pyMin = std::min(pyMin, verts[i].y);
            pyMax = std::max(pyMax, verts[i].y);
        }
        const int iy0 = std::max(sy0, static_cast<int>(std::floor(pyMin)));
        // borda de baixo exclusiva em triangulo/sprite (como na GS); linha/ponto pintam a linha do vertice. Antes +2:
        // os sprites do UN5 que vao ate y=448 com scissor 0-511 sujavam as linhas 448-449 do fb0, que ja sao paginas do
        // fb112, e todo present/textura no fb112 descia o fb0 inteiro.
        const int lastExtra = (type == GS_PRIM_POINT || type == GS_PRIM_LINE || type == GS_PRIM_LINESTRIP) ? 1 : 0;
        const int iy1 = std::min(sy1 + 1, static_cast<int>(std::ceil(pyMax)) + lastExtra);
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
            }
            else if (static_cast<uint32_t>(iy0) < t.dirtyY0 || static_cast<uint32_t>(iy1) > t.dirtyY1)
            {
                t.dirtyY0 = std::min<uint32_t>(t.dirtyY0, static_cast<uint32_t>(iy0));
                t.dirtyY1 = std::max<uint32_t>(t.dirtyY1, static_cast<uint32_t>(iy1));
                ++aliasEpoch;
            }
            t.gpuDirty = true;
        };
        markDirty(ct);
        if (zt && zwrite)
            markDirty(*zt);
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
    if (m_impl->ensure())
        m_impl->destroyAll();
}

void GSGLBackend::Reset()
{
    if (m_impl->ensure())
        m_impl->destroyAll();
    m_memory->Reset();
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
        m_impl->syncToVram(PageSpan{tex0.cbp >> 5, (tex0.cbp >> 5) + 2u});
    m_memory->LoadClut(tex0, texclut);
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
    im.transferActive = false;
    std::snprintf(im.syncWhyBuf, sizeof(im.syncWhyBuf), "xfer dir%u dbp=%u dbw=%u dpsm=0x%x %ux%u em %u,%u", dir,
                  static_cast<unsigned>(bb.dbp), static_cast<unsigned>(bb.dbw), static_cast<unsigned>(bb.dpsm),
                  static_cast<unsigned>(command.trxreg.rrw), static_cast<unsigned>(command.trxreg.rrh),
                  static_cast<unsigned>(command.trxpos.dsax), static_cast<unsigned>(command.trxpos.dsay));
    im.syncWhy = im.syncWhyBuf;
    if (dir == 1u || dir == 2u)
        im.syncToVram(src);
    if (dir == 0u || dir == 2u)
    {
        im.syncToVram(dst); // o resto das linhas do alvo continua valendo
        im.invalidateFromVram(dst);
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
        m_impl->invalidateFromVram(m_impl->transferPages);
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
    if (m_impl->ensure())
    {
        Impl &im = *m_impl;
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
    return m_memory->Present(request);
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
