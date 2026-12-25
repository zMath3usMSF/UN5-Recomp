#pragma once

// Language of the host's interface (F1 window, statistics, messages): English or Portuguese. Chosen in F1, saved as
// language=en|pt in ps2recomp_settings.ini; the launcher reads and writes the same key. First run: the system's language.
#include <atomic>

enum Ps2UiLang : int
{
    kPs2LangEn = 0,
    kPs2LangPt = 1
};
extern std::atomic<int> g_ps2UiLang; // ps2_runtime.cpp

inline const char *ps2Tr(const char *en, const char *pt)
{
    return g_ps2UiLang.load(std::memory_order_relaxed) == kPs2LangPt ? pt : en;
}

// ps2_host_win.cpp
bool ps2SystemLangIsPortuguese();
// Asks for a folder (empty = cancelled). UTF-8.
#include <string>
std::string ps2PickFolder(const char *title);
// The program starts again with the same command line once it has closed (main.cpp calls ps2RestartIfAsked at the end).
void ps2AskRestart();
bool ps2RestartAsked();
void ps2RestartIfAsked();
