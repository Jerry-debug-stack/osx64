#ifndef OS_CONSOLE_KEYMAP_H
#define OS_CONSOLE_KEYMAP_H

#include <stddef.h>
#include "machine/keyboard.h"

/* Encode a local key event as terminal input bytes.  Returns the number of
 * bytes written, or zero for keys that must not reach the PTY. */
size_t keymap_encode(keycode_t code, char *out, size_t capacity);

#endif
