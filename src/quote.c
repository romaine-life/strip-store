// Go's %q, as its errors quote what they name.
#include "internal.h"
#include <base/utf8.h>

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
        uint32_t c = utf8_decode(s, i, &n);
        // A byte that starts nothing well-formed is itself, 1 wide (U+FFFD written out is 3).
        bool valid = c != UTF8_REPLACEMENT || n != 1;
        if (!valid) c = (unsigned char)s.ptr[i];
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
