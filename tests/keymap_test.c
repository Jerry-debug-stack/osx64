#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "console/keymap.h"

static void expect(keycode_t key, const char *want, size_t want_length)
{
    char out[16];
    size_t length = keymap_encode(key, out, sizeof(out));
    if (length != want_length || memcmp(out, want, length) != 0) {
        fprintf(stderr, "key %#x: got %zu bytes, want %zu\n",
                key, length, want_length);
        assert(0);
    }
}

#define EXPECT(key, text) expect((key), (text), sizeof(text) - 1)

int main(void)
{
    EXPECT('a', "a");
    EXPECT('\n', "\r");
    EXPECT('\b', "\x7f");
    EXPECT((keycode_t)('a' | MOD_CTRL), "\x01");
    EXPECT((keycode_t)('c' | MOD_CTRL), "\x03");
    EXPECT((keycode_t)('d' | MOD_CTRL), "\x04");
    EXPECT((keycode_t)('z' | MOD_CTRL), "\x1a");
    EXPECT((keycode_t)('[' | MOD_CTRL), "\x1b");
    EXPECT((keycode_t)('\\' | MOD_CTRL), "\x1c");
    EXPECT((keycode_t)(']' | MOD_CTRL), "\x1d");
    EXPECT((keycode_t)('^' | MOD_CTRL), "\x1e");
    EXPECT((keycode_t)('_' | MOD_CTRL), "\x1f");
    EXPECT((keycode_t)('?' | MOD_CTRL), "\x7f");
    expect((keycode_t)('@' | MOD_CTRL), "\0", 1);
    expect((keycode_t)(' ' | MOD_CTRL), "\0", 1);
    EXPECT(KEY_UP | MOD_SHIFT, "\x1b[A");
    EXPECT(KEY_LEFT, "\x1b[D");
    EXPECT(KEY_HOME, "\x1b[H");
    EXPECT(KEY_END, "\x1b[F");
    EXPECT(KEY_DELETE, "\x1b[3~");
    EXPECT(KEY_F1, "\x1bOP");
    EXPECT(KEY_F5, "\x1b[15~");
    EXPECT(KEY_F12, "\x1b[24~");
    EXPECT((keycode_t)('x' | MOD_ALT), "\x1bx");
    puts("KEYMAP TEST PASS");
    return 0;
}
