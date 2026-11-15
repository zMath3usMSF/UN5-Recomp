#pragma once

// Controles do host: teclas e botoes de controle de cada jogador (P1/P2), editados na aba "Controles" do F1 e
// gravados em ps2recomp_settings.ini (chaves p1_* / p2_*). Pad.cpp le a entrada de cada porta por aqui.

#include <cstdint>
#include <iosfwd>
#include <string>

constexpr int kPadPlayers = 2;

// Botoes do PS2, na ordem das linhas da aba e das chaves do .ini.
enum Ps2PadButton : int
{
    kPadUp, kPadDown, kPadLeft, kPadRight,
    kPadCross, kPadCircle, kPadSquare, kPadTriangle,
    kPadL1, kPadR1, kPadL2, kPadR2, kPadL3, kPadR3,
    kPadSelect, kPadStart,
    kPadButtonCount
};

// Analogicos por teclado: esquerdo (cima, baixo, esquerda, direita) e direito (idem).
enum Ps2PadStickKey : int
{
    kStickLUp, kStickLDown, kStickLLeft, kStickLRight,
    kStickRUp, kStickRDown, kStickRLeft, kStickRRight,
    kStickKeyCount
};

struct Ps2PadPlayerConfig
{
    bool useKeyboard = true;
    int gamepad = -1;         // indice do controle (0..3), -1 = nenhum
    float deadzone = 0.15f;   // zona morta dos analogicos do controle
    int key[kPadButtonCount]{};         // codigo de tecla do raylib, 0 = sem tecla
    int stickKey[kStickKeyCount]{};
    int padButton[kPadButtonCount]{};   // GamepadButton do raylib, 0 = sem botao
};

// Entrada ja lida de um jogador: botoes ativos em nivel baixo (bit 0 = apertado), como no PS2.
struct Ps2PadSample
{
    uint16_t buttons = 0xFFFF;
    uint8_t lx = 0x80, ly = 0x80, rx = 0x80, ry = 0x80;
};

Ps2PadPlayerConfig &ps2PadConfig(int player);
void ps2PadConfigReset(int player);
// Le a entrada do jogador (so thread principal/qualquer thread que ja use o raylib, como o resto do Pad.cpp).
// allowKeyboardAnalog: o jogo esta em modo analogico (o teclado so mexe nos analogicos nesse modo).
Ps2PadSample ps2PadConfigPoll(int player, bool allowKeyboardAnalog);

const char *ps2PadButtonName(int button);       // "Cross", "L1", ...
const char *ps2PadStickKeyName(int stickKey);   // "Analog esquerdo: cima", ...
std::string ps2KeyName(int key);                // "Z", "Seta acima", "(nenhuma)"
std::string ps2GamepadButtonName(int button);   // "A / X", "LB", ...

// Persistencia no .ini do host (chamado por ps2_runtime.cpp).
bool ps2PadConfigLoadKey(const std::string &key, const std::string &value);
void ps2PadConfigWrite(std::ostream &out);
