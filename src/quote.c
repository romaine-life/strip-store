// Go's %q, as its errors quote what they name.
#include "internal.h"

// The code point at the front of s and its length in bytes; a byte that doesn't begin one is
// itself with *len 1 and *valid false.
static uint32_t quote_rune(str s, size_t *len, bool *valid) {
    const unsigned char *p = (const unsigned char *)s.ptr;
    *valid = true;
    *len = 1;
    uint32_t c = p[0];
    if (c < 0x80) return c;
    size_t n = c >= 0xF0 && c <= 0xF4 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 && c < 0xE0 ? 2 : 0;
    if (n == 0 || n > s.len) {
        *valid = false;
        return c;
    }
    uint32_t r = c & (n == 2 ? 0x1Fu : n == 3 ? 0x0Fu : 0x07u);
    for (size_t i = 1; i < n; i++) {
        if ((p[i] & 0xC0u) != 0x80u) {
            *valid = false;
            return c;
        }
        r = (r << 6) | (p[i] & 0x3Fu);
    }
    uint32_t least = n == 2 ? 0x80u : n == 3 ? 0x800u : 0x10000u;
    if (r < least || r > 0x10FFFFu || (r >= 0xD800u && r <= 0xDFFFu)) {
        *valid = false;
        return c;
    }
    *len = n;
    return r;
}

// The escape Go's %q names c by, "" for none.
static str quote_named(uint32_t c) {
    switch (c) {
    case '"':
        return STR("\\\"");
    case '\\':
        return STR("\\\\");
    case 0x07:
        return STR("\\a");
    case 0x08:
        return STR("\\b");
    case 0x0C:
        return STR("\\f");
    case '\n':
        return STR("\\n");
    case '\r':
        return STR("\\r");
    case '\t':
        return STR("\\t");
    case 0x0B:
        return STR("\\v");
    default:
        return STR("");
    }
}

void sstore_go_quote(str s, struct buf *out) {
    buf_put_byte(out, '"');
    size_t i = 0;
    while (i < s.len) {
        size_t n = 0;
        bool valid = false;
        uint32_t c = quote_rune(str_slice(s, i, s.len - i), &n, &valid);
        str named = valid ? quote_named(c) : STR("");
        if (named.len > 0) {
            buf_put(out, named);
        } else if (!valid || c < 0x20 || c == 0x7F) {
            buf_format(out, "\\x%02x", (unsigned)c);
        } else if ((c >= 0x80 && c <= 0x9F) || c == 0xAD || (c >= 0x200B && c <= 0x200F) ||
                   (c >= 0x2028 && c <= 0x202E) || (c >= 0x2060 && c <= 0x2064) || c == 0xFEFF) {
            buf_format(out, "\\u%04x", (unsigned)c);
        } else {
            buf_put(out, str_slice(s, i, n));
        }
        i += n;
    }
    buf_put_byte(out, '"');
}
