package stripstore

import (
	"testing"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// A PR closed without landing is told as a notice, with no instruction (AGT-31).
func TestAPRClosedWithoutLandingIsANotice(t *testing.T) {
	r := &row{Note: records.Note{Title: "Try a thing", URL: "https://pr/9", State: "closed"}}
	want := "**Closed without landing**\n\n| | |\n|---|---|\n| PR | [Try a thing](https://pr/9) |\n| state | closed |"
	if got := (&Store{}).finished(r); got != want {
		t.Fatalf("got\n%s\n\nwant\n%s", got, want)
	}
}
