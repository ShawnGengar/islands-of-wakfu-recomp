#pragma once

#include <cstddef>
#include <cstdint>

namespace wakfu {

struct ControlBindingEntry {
    const wchar_t* action_label;
    const wchar_t* keyboard_label;
    const wchar_t* gamepad_label;
};

// Keyboard virtual-key constants shared between InputManager and wakfu_launcher
namespace keybind {
inline constexpr uint32_t kMoveUp = 'W';
inline constexpr uint32_t kMoveDown = 'S';
inline constexpr uint32_t kMoveLeft = 'A';
inline constexpr uint32_t kMoveRight = 'D';

inline constexpr uint32_t kDpadUp = 0x26;     // VK_UP
inline constexpr uint32_t kDpadDown = 0x28;   // VK_DOWN
inline constexpr uint32_t kDpadLeft = 0x25;   // VK_LEFT
inline constexpr uint32_t kDpadRight = 0x27;  // VK_RIGHT

inline constexpr uint32_t kBtnAPrimary = 'J';
inline constexpr uint32_t kBtnAAlt = 0x0D;    // VK_RETURN
inline constexpr uint32_t kBtnBPrimary = 'K';
inline constexpr uint32_t kBtnBAlt = 0x08;    // VK_BACK
inline constexpr uint32_t kBtnX = 'U';
inline constexpr uint32_t kBtnY = 'I';

inline constexpr uint32_t kShoulderL = 'Q';
inline constexpr uint32_t kShoulderR = 'E';
inline constexpr uint32_t kTriggerLPrimary = 'Z';
inline constexpr uint32_t kTriggerLAlt = 0xA0;  // VK_LSHIFT (normalized via GetKeyState or WM_KEYDOWN VK_SHIFT)
inline constexpr uint32_t kTriggerLShift = 0x10; // VK_SHIFT
inline constexpr uint32_t kTriggerR = 'C';

inline constexpr uint32_t kStartPrimary = 0x20;  // VK_SPACE
inline constexpr uint32_t kStartAlt = 0x1B;      // VK_ESCAPE
inline constexpr uint32_t kBack = 0x09;          // VK_TAB
}  // namespace keybind

// Complete layout displayed in wakfu_launcher and synchronized with InputManager.
inline constexpr ControlBindingEntry kControlBindings[] = {
    {L"Movimento Personaggio", L"W / A / S / D", L"Stick Sinistro (LS)"},
    {L"Croce Direzionale / Menu", L"Frecce Direzionali (Su / Gi\x00F9 / Sx / Dx)", L"D-Pad"},
    {L"Conferma / Azione Primaria", L"J  oppure  Invio", L"Pulsante A"},
    {L"Indietro / Azione Secondaria", L"K  oppure  Backspace", L"Pulsante B"},
    {L"Attacco Leggero / Interazione", L"U", L"Pulsante X"},
    {L"Attacco Pesante / Wakfu", L"I", L"Pulsante Y"},
    {L"Parata / Dorsale Sinistro", L"Q", L"Pulsante LB"},
    {L"Schivata / Dorsale Destro", L"E", L"Pulsante RB"},
    {L"Grilletto Sinistro", L"Z  oppure  Shift SX", L"Grilletto LT"},
    {L"Grilletto Destro", L"C", L"Grilletto RT"},
    {L"Pausa / Menu", L"Spazio  oppure  Esc", L"Pulsante Start"},
    {L"Mappa / Opzioni Secondarie", L"Tab", L"Pulsante Back"},
    {L"Schermo Intero / Finestra", L"Alt + Invio", L"\x2014"},
    {L"Contatore FPS in-game", L"F3", L"\x2014"},
};

inline constexpr size_t kControlBindingCount = sizeof(kControlBindings) / sizeof(kControlBindings[0]);

}  // namespace wakfu
