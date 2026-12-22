// Go's %q, as its errors quote what they name.
#include "internal.h"
#include <gotext.h>

void sstore_go_quote(str s, struct buf *out) { gotext_quote(s, out); }
