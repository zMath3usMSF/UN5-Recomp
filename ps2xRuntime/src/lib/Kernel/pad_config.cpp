#include "../ps2_ui_lang.h"
#include "ps2_pad_config.h"

#include "raylib.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <ostream>

namespace
{
struct ButtonInfo
{
    const char *name;     // tambem o sufixo das chaves do .ini (minusculas)
    const char *label, *labelPt; // labelPt: null = the same
    uint16_t mask;        // bit do PS2 (nivel baixo = apertado)
    int defKey1, defKey2; // teclado padrao do P1 e do P2
    int defPad;           // botao do controle (raylib)
};

constexpr ButtonInfo kButtons[kPadButtonCount] = {
    {"up", "D-Pad up", "D-Pad cima", 1u << 4, KEY_UP, KEY_I, GAMEPAD_BUTTON_LEFT_FACE_UP},
    {"down", "D-Pad down", "D-Pad baixo", 1u << 6, KEY_DOWN, KEY_K, GAMEPAD_BUTTON_LEFT_FACE_DOWN},
    {"left", "D-Pad left", "D-Pad esquerda", 1u << 7, KEY_LEFT, KEY_J, GAMEPAD_BUTTON_LEFT_FACE_LEFT},
    {"right", "D-Pad right", "D-Pad direita", 1u << 5, KEY_RIGHT, KEY_L, GAMEPAD_BUTTON_LEFT_FACE_RIGHT},
    {"cross", "Cross (X)", nullptr, 1u << 14, KEY_X, KEY_KP_5, GAMEPAD_BUTTON_RIGHT_FACE_DOWN},
    {"circle", "Circle (O)", nullptr, 1u << 13, KEY_C, KEY_KP_6, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT},
    {"square", "Square", nullptr, 1u << 15, KEY_Z, KEY_KP_4, GAMEPAD_BUTTON_RIGHT_FACE_LEFT},
    {"triangle", "Triangle", nullptr, 1u << 12, KEY_V, KEY_KP_8, GAMEPAD_BUTTON_RIGHT_FACE_UP},
    {"l1", "L1", nullptr, 1u << 10, KEY_Q, KEY_KP_7, GAMEPAD_BUTTON_LEFT_TRIGGER_1},
    {"r1", "R1", nullptr, 1u << 11, KEY_E, KEY_KP_9, GAMEPAD_BUTTON_RIGHT_TRIGGER_1},
    {"l2", "L2", nullptr, 1u << 8, KEY_ONE, KEY_KP_1, GAMEPAD_BUTTON_LEFT_TRIGGER_2},
    {"r2", "R2", nullptr, 1u << 9, KEY_THREE, KEY_KP_3, GAMEPAD_BUTTON_RIGHT_TRIGGER_2},
    {"l3", "L3", nullptr, 1u << 1, KEY_LEFT_CONTROL, 0, GAMEPAD_BUTTON_LEFT_THUMB},
    {"r3", "R3", nullptr, 1u << 2, KEY_RIGHT_CONTROL, 0, GAMEPAD_BUTTON_RIGHT_THUMB},
    {"select", "Select", nullptr, 1u << 0, KEY_RIGHT_SHIFT, KEY_KP_0, GAMEPAD_BUTTON_MIDDLE_LEFT},
    {"start", "Start", nullptr, 1u << 3, KEY_ENTER, KEY_KP_ENTER, GAMEPAD_BUTTON_MIDDLE_RIGHT},
};

struct StickInfo
{
    const char *name;
    const char *label, *labelPt; // labelPt: null = the same
    int defKey1;
};

constexpr StickInfo kSticks[kStickKeyCount] = {
    {"l_up", "Left stick: up", "Analógico esquerdo: cima", KEY_W},     {"l_down", "Left stick: down", "Analógico esquerdo: baixo", KEY_S},
    {"l_left", "Left stick: left", "Analógico esquerdo: esquerda", KEY_A}, {"l_right", "Left stick: right", "Analógico esquerdo: direita", KEY_D},
    {"r_up", "Right stick: up", "Analógico direito: cima", 0},          {"r_down", "Right stick: down", "Analógico direito: baixo", 0},
    {"r_left", "Right stick: left", "Analógico direito: esquerda", 0},    {"r_right", "Right stick: right", "Analógico direito: direita", 0},
};

Ps2PadPlayerConfig g_cfg[kPadPlayers];
std::once_flag g_once;

void setDefaults(int p)
{
    Ps2PadPlayerConfig &c = g_cfg[p];
    c = Ps2PadPlayerConfig{};
    c.useKeyboard = true;
    c.gamepad = p; // P1 = controle 1, P2 = controle 2
    for (int i = 0; i < kPadButtonCount; ++i)
    {
        c.key[i] = p == 0 ? kButtons[i].defKey1 : kButtons[i].defKey2;
        c.padButton[i] = kButtons[i].defPad;
    }
    for (int i = 0; i < kStickKeyCount; ++i)
        c.stickKey[i] = p == 0 ? kSticks[i].defKey1 : 0;
}

void ensureInit()
{
    std::call_once(g_once, [] {
        for (int p = 0; p < kPadPlayers; ++p)
            setDefaults(p);
    });
}

uint8_t axisByte(float v)
{
    v = std::clamp(v, -1.0f, 1.0f);
    return static_cast<uint8_t>(std::lround((v + 1.0f) * 127.5f));
}

float deadzoned(float v, float dz)
{
    const float a = std::fabs(v);
    if (a <= dz)
        return 0.0f;
    const float s = (a - dz) / (1.0f - dz);
    return v < 0 ? -s : s;
}
} // namespace

Ps2PadPlayerConfig &ps2PadConfig(int player)
{
    ensureInit();
    return g_cfg[std::clamp(player, 0, kPadPlayers - 1)];
}

void ps2PadConfigReset(int player)
{
    ensureInit();
    setDefaults(std::clamp(player, 0, kPadPlayers - 1));
}

Ps2PadSample ps2PadConfigPoll(int player, bool allowKeyboardAnalog)
{
    ensureInit();
    Ps2PadSample out;
    if (player < 0 || player >= kPadPlayers || !IsWindowReady())
        return out;
    const Ps2PadPlayerConfig &c = g_cfg[player];

    if (c.gamepad >= 0 && IsGamepadAvailable(c.gamepad))
    {
        const float dz = std::clamp(c.deadzone, 0.0f, 0.9f);
        out.lx = axisByte(deadzoned(GetGamepadAxisMovement(c.gamepad, GAMEPAD_AXIS_LEFT_X), dz));
        out.ly = axisByte(deadzoned(GetGamepadAxisMovement(c.gamepad, GAMEPAD_AXIS_LEFT_Y), dz));
        out.rx = axisByte(deadzoned(GetGamepadAxisMovement(c.gamepad, GAMEPAD_AXIS_RIGHT_X), dz));
        out.ry = axisByte(deadzoned(GetGamepadAxisMovement(c.gamepad, GAMEPAD_AXIS_RIGHT_Y), dz));
        for (int i = 0; i < kPadButtonCount; ++i)
            if (c.padButton[i] > 0 && IsGamepadButtonDown(c.gamepad, c.padButton[i]))
                out.buttons = static_cast<uint16_t>(out.buttons & ~kButtons[i].mask);
    }

    if (c.useKeyboard)
    {
        for (int i = 0; i < kPadButtonCount; ++i)
            if (c.key[i] > 0 && IsKeyDown(c.key[i]))
                out.buttons = static_cast<uint16_t>(out.buttons & ~kButtons[i].mask);
        if (allowKeyboardAnalog)
        {
            auto down = [&](int s) { return c.stickKey[s] > 0 && IsKeyDown(c.stickKey[s]); };
            float lx = (down(kStickLRight) ? 1.0f : 0.0f) - (down(kStickLLeft) ? 1.0f : 0.0f);
            float ly = (down(kStickLDown) ? 1.0f : 0.0f) - (down(kStickLUp) ? 1.0f : 0.0f);
            float rx = (down(kStickRRight) ? 1.0f : 0.0f) - (down(kStickRLeft) ? 1.0f : 0.0f);
            float ry = (down(kStickRDown) ? 1.0f : 0.0f) - (down(kStickRUp) ? 1.0f : 0.0f);
            if (lx != 0.0f || ly != 0.0f)
            {
                out.lx = axisByte(lx);
                out.ly = axisByte(ly);
            }
            if (rx != 0.0f || ry != 0.0f)
            {
                out.rx = axisByte(rx);
                out.ry = axisByte(ry);
            }
        }
    }
    return out;
}

const char *ps2PadButtonName(int b) { return b >= 0 && b < kPadButtonCount ? ps2Tr(kButtons[b].label, kButtons[b].labelPt ? kButtons[b].labelPt : kButtons[b].label) : "?"; }
const char *ps2PadStickKeyName(int s) { return s >= 0 && s < kStickKeyCount ? ps2Tr(kSticks[s].label, kSticks[s].labelPt) : "?"; }

std::string ps2KeyName(int key)
{
    if (key <= 0)
        return ps2Tr("(none)", "(nenhuma)");
    if ((key >= KEY_A && key <= KEY_Z) || (key >= KEY_ZERO && key <= KEY_NINE))
        return std::string(1, static_cast<char>(key));
    if (key >= KEY_F1 && key <= KEY_F12)
        return "F" + std::to_string(key - KEY_F1 + 1);
    if (key >= KEY_KP_0 && key <= KEY_KP_9)
        return "Num " + std::to_string(key - KEY_KP_0);
    struct N { int k; const char *n; };
    static const N names[] = {
        {KEY_UP, ps2Tr("Up arrow", "Seta para cima")}, {KEY_DOWN, ps2Tr("Down arrow", "Seta para baixo")}, {KEY_LEFT, ps2Tr("Left arrow", "Seta esquerda")}, {KEY_RIGHT, ps2Tr("Right arrow", "Seta direita")},
        {KEY_ENTER, "Enter"}, {KEY_KP_ENTER, "Num Enter"}, {KEY_SPACE, ps2Tr("Space", "Espaço")}, {KEY_ESCAPE, "Esc"}, {KEY_TAB, "Tab"},
        {KEY_BACKSPACE, "Backspace"}, {KEY_INSERT, "Insert"}, {KEY_DELETE, "Delete"}, {KEY_HOME, "Home"}, {KEY_END, "End"},
        {KEY_PAGE_UP, "Page Up"}, {KEY_PAGE_DOWN, "Page Down"}, {KEY_LEFT_SHIFT, ps2Tr("Left Shift", "Shift esq.")}, {KEY_RIGHT_SHIFT, ps2Tr("Right Shift", "Shift dir.")},
        {KEY_LEFT_CONTROL, ps2Tr("Left Ctrl", "Ctrl esq.")}, {KEY_RIGHT_CONTROL, ps2Tr("Right Ctrl", "Ctrl dir.")}, {KEY_LEFT_ALT, ps2Tr("Left Alt", "Alt esq.")}, {KEY_RIGHT_ALT, ps2Tr("Right Alt", "Alt dir.")},
        {KEY_KP_DECIMAL, "Num ,"}, {KEY_KP_DIVIDE, "Num /"}, {KEY_KP_MULTIPLY, "Num *"}, {KEY_KP_SUBTRACT, "Num -"},
        {KEY_KP_ADD, "Num +"}, {KEY_COMMA, ","}, {KEY_PERIOD, "."}, {KEY_SLASH, "/"}, {KEY_SEMICOLON, ";"}, {KEY_APOSTROPHE, "'"},
        {KEY_MINUS, "-"}, {KEY_EQUAL, "="}, {KEY_LEFT_BRACKET, "["}, {KEY_RIGHT_BRACKET, "]"}, {KEY_BACKSLASH, "\\"}, {KEY_GRAVE, "`"},
        {KEY_CAPS_LOCK, "Caps Lock"},
    };
    for (const N &n : names)
        if (n.k == key)
            return n.n;
    return ps2Tr("Key ", "Tecla ") + std::to_string(key);
}

std::string ps2GamepadButtonName(int b)
{
    switch (b)
    {
    case GAMEPAD_BUTTON_LEFT_FACE_UP: return ps2Tr("D-Pad up", "D-Pad cima");
    case GAMEPAD_BUTTON_LEFT_FACE_RIGHT: return ps2Tr("D-Pad right", "D-Pad direita");
    case GAMEPAD_BUTTON_LEFT_FACE_DOWN: return ps2Tr("D-Pad down", "D-Pad baixo");
    case GAMEPAD_BUTTON_LEFT_FACE_LEFT: return ps2Tr("D-Pad left", "D-Pad esquerda");
    case GAMEPAD_BUTTON_RIGHT_FACE_UP: return "Y / Triangle";
    case GAMEPAD_BUTTON_RIGHT_FACE_RIGHT: return "B / Circle";
    case GAMEPAD_BUTTON_RIGHT_FACE_DOWN: return "A / Cross";
    case GAMEPAD_BUTTON_RIGHT_FACE_LEFT: return "X / Square";
    case GAMEPAD_BUTTON_LEFT_TRIGGER_1: return "LB / L1";
    case GAMEPAD_BUTTON_LEFT_TRIGGER_2: return "LT / L2";
    case GAMEPAD_BUTTON_RIGHT_TRIGGER_1: return "RB / R1";
    case GAMEPAD_BUTTON_RIGHT_TRIGGER_2: return "RT / R2";
    case GAMEPAD_BUTTON_MIDDLE_LEFT: return "Select / Back";
    case GAMEPAD_BUTTON_MIDDLE: return "Guide";
    case GAMEPAD_BUTTON_MIDDLE_RIGHT: return "Start";
    case GAMEPAD_BUTTON_LEFT_THUMB: return ps2Tr("L3 (left stick)", "L3 (analógico esq.)");
    case GAMEPAD_BUTTON_RIGHT_THUMB: return ps2Tr("R3 (right stick)", "R3 (analógico dir.)");
    default: return ps2Tr("(none)", "(nenhum)");
    }
}

bool ps2PadConfigLoadKey(const std::string &key, const std::string &value)
{
    ensureInit();
    if (key.size() < 4 || key[0] != 'p' || key[2] != '_' || key[1] < '1' || key[1] > '0' + kPadPlayers)
        return false;
    Ps2PadPlayerConfig &c = g_cfg[key[1] - '1'];
    const std::string k = key.substr(3);
    const int v = std::atoi(value.c_str());
    if (k == "keyboard") { c.useKeyboard = v != 0; return true; }
    if (k == "gamepad") { c.gamepad = std::clamp(v, -1, 3); return true; }
    if (k == "deadzone") { c.deadzone = std::clamp(static_cast<float>(std::atof(value.c_str())), 0.0f, 0.9f); return true; }
    if (k.rfind("key_", 0) == 0)
    {
        for (int i = 0; i < kPadButtonCount; ++i)
            if (k.substr(4) == kButtons[i].name) { c.key[i] = std::max(v, 0); return true; }
    }
    else if (k.rfind("stick_", 0) == 0)
    {
        for (int i = 0; i < kStickKeyCount; ++i)
            if (k.substr(6) == kSticks[i].name) { c.stickKey[i] = std::max(v, 0); return true; }
    }
    else if (k.rfind("pad_", 0) == 0)
    {
        for (int i = 0; i < kPadButtonCount; ++i)
            if (k.substr(4) == kButtons[i].name) { c.padButton[i] = std::clamp(v, 0, 17); return true; }
    }
    return false;
}

void ps2PadConfigWrite(std::ostream &out)
{
    ensureInit();
    out << "[controls]\n";
    for (int p = 0; p < kPadPlayers; ++p)
    {
        const Ps2PadPlayerConfig &c = g_cfg[p];
        const std::string pre = "p" + std::to_string(p + 1) + "_";
        out << pre << "keyboard=" << (c.useKeyboard ? 1 : 0) << "\n";
        out << pre << "gamepad=" << c.gamepad << "\n";
        out << pre << "deadzone=" << c.deadzone << "\n";
        for (int i = 0; i < kPadButtonCount; ++i)
            out << pre << "key_" << kButtons[i].name << "=" << c.key[i] << "\n";
        for (int i = 0; i < kStickKeyCount; ++i)
            out << pre << "stick_" << kSticks[i].name << "=" << c.stickKey[i] << "\n";
        for (int i = 0; i < kPadButtonCount; ++i)
            out << pre << "pad_" << kButtons[i].name << "=" << c.padButton[i] << "\n";
    }
}
