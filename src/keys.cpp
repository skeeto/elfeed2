#include "keys.hpp"

#include <wx/event.h>
#include <wx/window.h>

#if defined(__WXMSW__)
#include <windows.h>
#elif defined(__WXGTK__)
#include <gtk/gtk.h>
#endif

int command_char(const wxKeyEvent &e)
{
    uint32_t c = key_event_char(e);
    int code = e.GetKeyCode();
    if (c == KEY_CHAR_UNKNOWN) {
        // The key-code dispatch this replaced, minus its Shift+digit
        // misfire: a shifted non-letter is some other character, and
        // the code can't say which.
        if (e.HasModifiers()) return 0;
        if (code >= 'A' && code <= 'Z')
            return e.ShiftDown() ? code : code - 'A' + 'a';
        if (code > 0x20 && code < 0x7F && !e.ShiftDown()) return code;
        return 0;
    }
    bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    // A letter key on a non-Latin layout (Cyrillic, Greek, Hebrew,
    // ...). Every port reports the Latin letter of the key as its
    // code, which is how these layouts have reached j/k all along.
    // Only letter keys: the AZERTY `é` key reports '2', and must not
    // arm a count. Where such a key types ASCII punctuation (Greek Q
    // is `;`), the Latin letter still wins, but only on a layout that
    // is non-Latin, since Dvorak's `'` on the Q key is meant as typed.
    if (!letter && c && !e.HasModifiers() && code >= 'A' && code <= 'Z' &&
        (c >= 0x80 || (c > 0x20 && c < 0x7F && layout_non_latin(e))))
        return e.ShiftDown() ? code : code - 'A' + 'a';
    if (c > 0x20 && c < 0x7F) {
        if (c >= 'a' && c <= 'z' && e.ShiftDown()) c -= 'a' - 'A';
        else if (c >= 'A' && c <= 'Z' && !e.ShiftDown()) c += 'a' - 'A';
        return (int)c;
    }
    return 0;
}

#if defined(__WXMSW__)

uint32_t msw_key_char(unsigned vk, unsigned scan,
                      const unsigned char state[256], void *hkl)
{
    WCHAR buf[8];
    // Flag 4 (Windows 10 1607+) leaves the kernel's dead-key state
    // alone, so a dead key pressed here still composes normally.
    // Older Windows ignores it and the dead key is spent here, in a
    // list where nothing was being composed anyway.
    int n = ToUnicodeEx(vk, scan, state, buf, 8, 4, (HKL)hkl);
    // -1 is a dead key, with its spacing form in buf.
    if (n == 1 || n == -1) return buf[0];
    return 0;
}

uint32_t key_event_char(const wxKeyEvent &e)
{
    // CHAR_HOOK reports AltGr as Ctrl+Alt, which is what Windows
    // itself treats them as; the layout decides whether the chord
    // types anything. Ctrl or Alt alone are shortcuts.
    if (e.MetaDown()) return 0;
    if (e.ControlDown() != e.AltDown()) return 0;
    BYTE state[256];
    if (!GetKeyboardState(state)) return KEY_CHAR_UNKNOWN;
    state[VK_CAPITAL] = 0;  // letters take their case from Shift
    unsigned vk = e.GetRawKeyCode();
    unsigned scan = (e.GetRawKeyFlags() >> 16) & 0xff;
    HKL hkl = GetKeyboardLayout(0);
    uint32_t c = msw_key_char(vk, scan, state, hkl);
    if (c && e.ControlDown()) {
        // AltGr counts only where it changes the character, so that
        // Ctrl+Alt on a key the layout leaves alone is no command.
        for (int k : {VK_CONTROL, VK_LCONTROL, VK_RCONTROL,
                      VK_MENU, VK_LMENU, VK_RMENU})
            state[k] = 0;
        if (msw_key_char(vk, scan, state, hkl) == c) return 0;
    }
    return c;
}

bool layout_non_latin(const wxKeyEvent &)
{
    HKL hkl = GetKeyboardLayout(0);
    unsigned scan = 0x1E;  // the US `A` position on every PC keyboard
    unsigned vk = MapVirtualKeyExW(scan, MAPVK_VSC_TO_VK, hkl);
    BYTE state[256] = {};
    return msw_key_char(vk, scan, state, hkl) >= 0x80;
}

void watch_composition(wxWindow *) {}

// wxMSW sends no CHAR_HOOK while an IME composes, so the question
// never comes up.
bool text_composing(wxWindow *) { return false; }

#elif defined(__WXGTK__)

// AltGr counts only where it changes the character, so AltGr with a
// key it doesn't affect (the keypad, most letters) isn't a command.
static bool altgr_changes(GdkEventKey *k, uint32_t c)
{
    GdkKeymap *map =
        gdk_keymap_get_for_display(gdk_window_get_display(k->window));
    guint keyval;
    auto st = (GdkModifierType)(k->state & ~GDK_MOD5_MASK);
    if (!gdk_keymap_translate_keyboard_state(map, k->hardware_keycode, st,
                                             k->group, &keyval,
                                             nullptr, nullptr, nullptr))
        return true;
    return gdk_keyval_to_unicode(keyval) != c;
}

uint32_t key_event_char(const wxKeyEvent &e)
{
    if (e.MetaDown()) return 0;
    // The raw code is the event's keyval, which the layout, Shift
    // and AltGr have already chosen.
    uint32_t c = gdk_keyval_to_unicode(e.GetRawKeyCode());
    if (e.ControlDown() && e.AltDown()) {
        // wxGTK reports AltGr (Mod5) as Ctrl+Alt, as on Windows, but
        // here a real Ctrl+Alt+J still carries the keyval j. Only
        // the event's own state tells the two apart.
        GdkEvent *ev = gtk_get_current_event();
        if (!ev) return 0;
        bool altgr = false;
        if (ev->type == GDK_KEY_PRESS) {
            GdkEventKey *k = &ev->key;
            altgr = (k->state & GDK_MOD5_MASK) &&
                    !(k->state & (GDK_CONTROL_MASK | GDK_MOD1_MASK)) &&
                    altgr_changes(k, c);
        }
        gdk_event_free(ev);
        return altgr ? c : 0;
    }
    if (e.ControlDown() || e.AltDown()) return 0;
    return c;
}

bool layout_non_latin(const wxKeyEvent &)
{
    GdkKeymap *map = gdk_keymap_get_for_display(gdk_display_get_default());
    int group = 0;
    if (GdkEvent *ev = gtk_get_current_event()) {
        if (ev->type == GDK_KEY_PRESS) group = ev->key.group;
        gdk_event_free(ev);
    }
    // 38 is the US `A` position: evdev's KEY_A plus the X offset of
    // 8, which GDK keeps on Wayland too.
    guint keyval;
    if (!gdk_keymap_translate_keyboard_state(map, 38, (GdkModifierType)0,
                                             group, &keyval,
                                             nullptr, nullptr, nullptr))
        return false;
    return gdk_keyval_to_unicode(keyval) >= 0x80;
}

static const char composing_key[] = "elfeed2-composing";

static void on_preedit_changed(GtkEntry *entry, gchar *preedit, gpointer)
{
    g_object_set_data(G_OBJECT(entry), composing_key,
                      GINT_TO_POINTER(preedit && *preedit));
}

// GtkEntry keeps its IM context private, so follow the pre-edit
// string through the signal it re-emits.
void watch_composition(wxWindow *w)
{
    GtkWidget *widget = w->GetHandle();
    if (widget && GTK_IS_ENTRY(widget))
        g_signal_connect(widget, "preedit-changed",
                         G_CALLBACK(on_preedit_changed), nullptr);
}

bool text_composing(wxWindow *w)
{
    GtkWidget *widget = w->GetHandle();
    return widget &&
           g_object_get_data(G_OBJECT(widget), composing_key) != nullptr;
}

#elif !defined(__WXOSX__)

uint32_t key_event_char(const wxKeyEvent &) { return KEY_CHAR_UNKNOWN; }
bool layout_non_latin(const wxKeyEvent &) { return false; }
void watch_composition(wxWindow *) {}
bool text_composing(wxWindow *) { return false; }

#endif
