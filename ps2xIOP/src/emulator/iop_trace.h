#pragma once

// Rastreio do IOP em iop_trace.txt (pasta de trabalho), para achar onde a carga dos sons trava.
//   PS2_IOP_TRACE=1    desde o inicio
//   PS2_IOP_TRACE=snd  a partir da primeira abertura do SNDDATA.BIN (inicio da carga da luta)
// Ate 400 mil linhas; linhas iguais seguidas viram uma so com a contagem.

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ps2x::iop::detail
{
    struct IopTrace
    {
        int mode = -1; // -1 = ainda nao leu o ambiente, 0 = desligado, 1 = gravando, 2 = esperando o SNDDATA
        std::FILE *file = nullptr;
        uint32_t lines = 0;
        char last[256] = {};
        uint32_t repeats = 0;

        static IopTrace &get()
        {
            static IopTrace s;
            if (s.mode < 0)
            {
                const char *e = std::getenv("PS2_IOP_TRACE");
                s.mode = !e || !e[0] || e[0] == '0' ? 0 : (e[0] == 's' || e[0] == 'S') ? 2 : 1;
                if (s.mode == 1)
                    s.open();
            }
            return s;
        }

        void open()
        {
            if (!file)
                file = std::fopen("iop_trace.txt", "w");
            std::fprintf(stderr, "[IOP trace] gravando iop_trace.txt\n");
        }

        bool on() const { return mode == 1 && file != nullptr && lines < 400000u; }

        // Chamado em cada open: liga o modo "snd" na primeira abertura do SNDDATA.
        void onOpen(const char *name)
        {
            if (mode == 2 && name && std::strstr(name, "SNDDATA"))
            {
                mode = 1;
                open();
            }
        }

        void line(const char *fmt, ...)
        {
            if (!on())
                return;
            char buf[256];
            va_list ap;
            va_start(ap, fmt);
            std::vsnprintf(buf, sizeof(buf), fmt, ap);
            va_end(ap);
            if (std::strcmp(buf, last) == 0)
            {
                ++repeats;
                return;
            }
            flushRepeats();
            std::fputs(buf, file);
            std::fputc('\n', file);
            std::memcpy(last, buf, sizeof(last));
            if ((++lines % 64u) == 0u)
                std::fflush(file);
        }

        void flushRepeats()
        {
            if (repeats)
            {
                std::fprintf(file, "   (x%u)\n", repeats);
                repeats = 0;
                ++lines;
            }
        }
    };
}
