#include "keys.hpp"

#include <wx/event.h>
#include <wx/window.h>

#import <AppKit/AppKit.h>
#include <Carbon/Carbon.h>

static uint32_t translate(const void *uchr, unsigned keycode, UInt32 mods)
{
    UInt32 dead = 0;
    UniChar buf[4];
    UniCharCount n = 0;
    // No-dead-keys yields a dead key's spacing form (`^`, `` ` ``)
    // and keeps the translation free of state between presses.
    OSStatus err = UCKeyTranslate((const UCKeyboardLayout *)uchr,
                                  (UInt16)keycode, kUCKeyActionDown,
                                  mods, LMGetKbdType(),
                                  kUCKeyTranslateNoDeadKeysMask,
                                  &dead, 4, &n, buf);
    if (err != noErr || n != 1) return 0;
    return buf[0];
}

uint32_t mac_key_char(const void *uchr, unsigned keycode,
                      unsigned long nsflags)
{
    UInt32 mods = 0;
    if (nsflags & NSEventModifierFlagShift) mods |= shiftKey >> 8;
    uint32_t c = translate(uchr, keycode, mods);
    if (!(nsflags & NSEventModifierFlagOption)) return c;
    // Option counts only where it changes the character, as for the
    // German Option+L `@`. The keypad and US Option+` (a dead key
    // whose spacing form is the plain backquote) type the same with
    // it, and Option chords there have never been commands.
    uint32_t o = translate(uchr, keycode, mods | optionKey >> 8);
    return o == c ? 0 : o;
}

uint32_t key_event_char(const wxKeyEvent &e)
{
    // wxOSX derives the key code from the Command layer, which is
    // what gives Russian and Greek layouts Latin letters, but on
    // "Dvorak - QWERTY Cmd" that layer is QWERTY while typing is
    // Dvorak. Translate with the modifiers actually held instead;
    // command_char falls back to the code for non-Latin results.
    if (e.ControlDown() || e.RawControlDown()) return 0;
    // The keyboard layout under the current input source, so an
    // input method (Kotoeri, Pinyin) still yields its ASCII layout.
    TISInputSourceRef src = TISCopyCurrentKeyboardLayoutInputSource();
    if (!src) return KEY_CHAR_UNKNOWN;
    uint32_t c = KEY_CHAR_UNKNOWN;
    CFDataRef data = (CFDataRef)TISGetInputSourceProperty(
        src, kTISPropertyUnicodeKeyLayoutData);
    if (data)
        c = mac_key_char(CFDataGetBytePtr(data), e.GetRawKeyCode(),
                         e.GetRawKeyFlags());
    CFRelease(src);
    return c;
}

bool layout_non_latin(const wxKeyEvent &)
{
    TISInputSourceRef src = TISCopyCurrentKeyboardLayoutInputSource();
    if (!src) return false;
    bool r = false;
    CFDataRef data = (CFDataRef)TISGetInputSourceProperty(
        src, kTISPropertyUnicodeKeyLayoutData);
    if (data)
        r = mac_key_char(CFDataGetBytePtr(data), kVK_ANSI_A, 0) >= 0x80;
    CFRelease(src);
    return r;
}

void watch_composition(wxWindow *) {}

// CHAR_HOOK comes from the field editor's keyDown: before the input
// context sees the key, so marked text is still there for the Return
// that will accept it or the Escape that will cancel it.
bool text_composing(wxWindow *w)
{
    id view = (id)w->GetHandle();
    if (![view isKindOfClass:[NSControl class]]) return false;
    NSText *editor = [(NSControl *)view currentEditor];
    if (![editor conformsToProtocol:@protocol(NSTextInputClient)])
        return false;
    return [(id<NSTextInputClient>)editor hasMarkedText];
}
