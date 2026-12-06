#ifndef ELFEED_KEYS_HPP
#define ELFEED_KEYS_HPP

// Single-key commands (j, k, digits, /, +, presets) dispatch from
// wxEVT_CHAR_HOOK, which runs early enough to keep keys away from the
// native list's type-ahead and wxHtmlWindow's scrolling. But its key
// code names the key, not the character: the US character on GTK,
// the VK on Windows, the Command layer on macOS. On AZERTY, German or
// Swiss layouts digits, `/` and `+` then never matched, and Shift+1
// fired `preset 1`. These helpers translate the event to the
// character the layout types instead, once per platform.

#include <cstdint>

class wxKeyEvent;
class wxWindow;

// The ASCII character (0x21-0x7E) that `e` types for command
// dispatch, or 0 when it types none or a command modifier (Ctrl, Cmd,
// Alt) is held. AltGr on Windows/GTK and Option on macOS still count
// where they change the character typed, as `@` and `\` need on
// many European layouts.
// Letters take their case from Shift alone, never Caps Lock, as the
// key-code dispatch did. On non-Latin layouts (Russian, Greek, ...)
// a letter key falls back to the Latin letter the port reports, so
// those users keep the bindings they had, even where the key types
// punctuation (Greek Q is `;`, Hebrew Q is `/`).
int command_char(const wxKeyEvent &e);

// True while an input method is composing in text control `w`: the
// Return or Escape that confirms or cancels a CJK conversion must go
// to the IME, not to our handler. watch_composition must have been
// called on `w` first (GTK tracks it by signal; macOS asks the field
// editor; Windows sends no CHAR_HOOK while composing).
void watch_composition(wxWindow *w);
bool text_composing(wxWindow *w);

// The platform half of command_char: the character `e` types with
// its Shift/AltGr/Option state, 0 when a command modifier rules it
// out or the key types nothing, or KEY_CHAR_UNKNOWN when the port
// can't say (no layout data), so the caller uses the key code.
constexpr uint32_t KEY_CHAR_UNKNOWN = 0xFFFFFFFF;
uint32_t key_event_char(const wxKeyEvent &e);

// True when the active layout writes a non-Latin script, judged by
// the key in the US `A` position typing a non-ASCII character. That
// tells Greek, where the Q key's `;` stands in for `q`, apart from
// Dvorak, where the same key's `'` really is meant (and where the
// macOS "QWERTY Cmd" variant and GTK still report it as Q).
bool layout_non_latin(const wxKeyEvent &e);

// Per-platform translators behind command_char, free of wx so they
// can be exercised against arbitrary layouts. They return the UTF-16
// unit typed (dead keys give their spacing form), or 0 for none.
#if defined(_WIN32)
// `state` as from GetKeyboardState, `hkl` an HKL.
uint32_t msw_key_char(unsigned vk, unsigned scan,
                      const unsigned char state[256], void *hkl);
#elif defined(__APPLE__)
// `uchr` is a layout's kTISPropertyUnicodeKeyLayoutData bytes,
// `nsflags` the NSEvent modifierFlags. Only Shift and Option apply.
uint32_t mac_key_char(const void *uchr, unsigned keycode,
                      unsigned long nsflags);
#endif

#endif
