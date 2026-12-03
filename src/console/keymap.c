#include <stdbool.h>
#include "console/keymap.h"

size_t keymap_encode(keycode_t code, char *out, size_t capacity)
{
    uint8_t key = code & 0xff;
    uint16_t mod = code & 0xff00;
    size_t n = 0;
#define PUT(ch)                                                                                    \
    do {                                                                                           \
        if (n < capacity)                                                                          \
            out[n++] = (char)(ch);                                                                 \
    } while (0)
    if (mod & MOD_ALT) {
        if (key >= 32 && key < 127) {
            PUT(0x1b);
            PUT(key);
        }
        return n;
    }
    if (mod & MOD_CTRL) {
        unsigned char ctrl = 0;
        bool have_ctrl = true;
        if (key >= 'a' && key <= 'z')
            ctrl = (unsigned char)(key - 'a' + 1);
        else if (key >= 'A' && key <= 'Z')
            ctrl = (unsigned char)(key - 'A' + 1);
        else if (key == '@' || key == ' ')
            ctrl = 0;
        else if (key == '[')
            ctrl = 0x1b;
        else if (key == '\\')
            ctrl = 0x1c;
        else if (key == ']')
            ctrl = 0x1d;
        else if (key == '^')
            ctrl = 0x1e;
        else if (key == '_')
            ctrl = 0x1f;
        else if (key == '?')
            ctrl = 0x7f;
        else
            have_ctrl = false;
        if (have_ctrl)
            PUT(ctrl);
        return n;
    }
    switch (key) {
        case '\n':
            PUT('\r');
            break;
        case '\b':
            PUT(0x7f);
            break;
        case 0x1b:
            PUT(0x1b);
            break;
        case '\t':
            if (mod & MOD_SHIFT) {
                PUT(0x1b);
                PUT('[');
                PUT('Z');
            } else
                PUT('\t');
            break;
        case KEY_UP:
            PUT(0x1b);
            PUT('[');
            PUT('A');
            break;
        case KEY_DOWN:
            PUT(0x1b);
            PUT('[');
            PUT('B');
            break;
        case KEY_RIGHT:
            PUT(0x1b);
            PUT('[');
            PUT('C');
            break;
        case KEY_LEFT:
            PUT(0x1b);
            PUT('[');
            PUT('D');
            break;
        case KEY_HOME:
            PUT(0x1b);
            PUT('[');
            PUT('H');
            break;
        case KEY_END:
            PUT(0x1b);
            PUT('[');
            PUT('F');
            break;
        case KEY_INSERT:
            PUT(0x1b);
            PUT('[');
            PUT('2');
            PUT('~');
            break;
        case KEY_DELETE:
            PUT(0x1b);
            PUT('[');
            PUT('3');
            PUT('~');
            break;
        case KEY_PGUP:
            PUT(0x1b);
            PUT('[');
            PUT('5');
            PUT('~');
            break;
        case KEY_PGDN:
            PUT(0x1b);
            PUT('[');
            PUT('6');
            PUT('~');
            break;
        case KEY_F1:
            PUT(0x1b);
            PUT('O');
            PUT('P');
            break;
        case KEY_F2:
            PUT(0x1b);
            PUT('O');
            PUT('Q');
            break;
        case KEY_F3:
            PUT(0x1b);
            PUT('O');
            PUT('R');
            break;
        case KEY_F4:
            PUT(0x1b);
            PUT('O');
            PUT('S');
            break;
        case KEY_F5:
            PUT(0x1b);
            PUT('[');
            PUT('1');
            PUT('5');
            PUT('~');
            break;
        case KEY_F6:
            PUT(0x1b);
            PUT('[');
            PUT('1');
            PUT('7');
            PUT('~');
            break;
        case KEY_F7:
            PUT(0x1b);
            PUT('[');
            PUT('1');
            PUT('8');
            PUT('~');
            break;
        case KEY_F8:
            PUT(0x1b);
            PUT('[');
            PUT('1');
            PUT('9');
            PUT('~');
            break;
        case KEY_F9:
            PUT(0x1b);
            PUT('[');
            PUT('2');
            PUT('0');
            PUT('~');
            break;
        case KEY_F10:
            PUT(0x1b);
            PUT('[');
            PUT('2');
            PUT('1');
            PUT('~');
            break;
        case KEY_F11:
            PUT(0x1b);
            PUT('[');
            PUT('2');
            PUT('3');
            PUT('~');
            break;
        case KEY_F12:
            PUT(0x1b);
            PUT('[');
            PUT('2');
            PUT('4');
            PUT('~');
            break;
        default:
            if (key >= 32 && key < 127)
                PUT(key);
            break;
    }
#undef PUT
    return n;
}
