// notice_test.go, as the Rust carried it over (tests/notice_test.rs).
#include "support.h"

// A PR closed without landing is told as a notice, with no instruction (AGT-31).
TEST(a_pr_closed_without_landing_is_a_notice) {
    struct opened o = open_store();
    struct sstore_row r = {0};
    r.note = note_json("{\"host\":\"\",\"repo\":\"\",\"number\":0,\"title\":\"Try a thing\",\"url\":\"https://pr/9\","
                       "\"state\":\"closed\",\"detail\":\"\",\"updated\":0,\"pane\":\"\",\"session\":\"\"}");
    struct buf got = fresh();
    sstore_finished(o.s, &r, &got);
    EXPECT_STR_EQ(B(got), STR("**Closed without landing**\n\n| | |\n|---|---|\n| PR | [Try a thing](https://pr/9) |\n"
                              "| state | closed |"));
    buf_drop(&got);
    sstore_row_drop(&r);
    opened_drop(&o);
}
