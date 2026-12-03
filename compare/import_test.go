// The import of the files kept before the store (ATT-102), side by side: TestCompareImport
// writes cases of old pr-strip and tmux-strip folders, two copies of each, imports the Go's
// copy into a Go store that some operations ran on first, and records the store's view,
// the error and which folders are left. The Rust's compare_import test (rust/tests/
// compare.rs) does the same with the other copy. Skipped unless CMP_IMPORT is set.
package compare

import (
	"encoding/json"
	"fmt"
	mrand "math/rand/v2"
	"os"
	"path/filepath"
	"strings"
	"testing"

	records "forgejo.romaine.life/romaine-life/strip-protocol"
	stripstore "forgejo.romaine.life/romaine-life/strip-store"
)

// ImportCase is one case: the operations run on the store before the import.
type ImportCase struct {
	Seeds []Op `json:"seeds"`
}

// genImport writes case i's old folders under base and says its seeds.
func genImport(t *testing.T, r *mrand.Rand, bases []string) ImportCase {
	pick := func(xs ...string) string { return xs[r.IntN(len(xs))] }
	files := map[string]string{}
	var names []string
	at := base
	note := func() records.Note {
		at += 1 + r.Int64N(100)
		i := r.IntN(3)
		n := notes(i)
		n.Repo = pick("o/r", "o/tool", "o/home")
		n.URL = pick(fmt.Sprintf("https://h/%s/pulls/%d", n.Repo, i+1), "")
		if n.URL == "" && r.IntN(2) == 0 {
			n.URL = fmt.Sprintf("https://h/%s/pulls/%d", n.Repo, i+1)
		}
		n.Updated = at
		n.State = pick("open", "awaiting", "CI running", "merged", "closed", "MERGED")
		n.Detail = pick("", "d <b> &  ")
		n.Session, n.Pane = pick("s1", "s2", "s3", ""), pick("%1", "%2", "")
		if r.IntN(3) == 0 {
			n.Head = "aaaaaaa"
		}
		return n
	}
	for k := r.IntN(7); k > 0; k-- {
		name := fmt.Sprintf("pr-strip/%s-%d.json", pick("r", "tool", "home", "x"), r.IntN(5))
		switch r.IntN(10) {
		case 0:
			files[name] = "{"
		case 1:
			files[name] = `"a string"`
		default:
			b, _ := json.Marshal(note())
			files[name] = string(b)
		}
		names = append(names, strings.TrimPrefix(name, "pr-strip/"))
	}
	for _, session := range []string{"s1", "s2", "s3"} {
		if r.IntN(2) == 0 {
			continue
		}
		var lines []string
		count := r.IntN(6)
		if r.IntN(8) == 0 {
			count = 290 + r.IntN(20) // around what is kept
		}
		for range count {
			switch r.IntN(12) {
			case 0:
				lines = append(lines, "not json")
			case 1:
				lines = append(lines, "")
			default:
				b, _ := json.Marshal(note())
				lines = append(lines, string(b))
			}
		}
		files["pr-strip/history/"+session+".jsonl"] = strings.Join(lines, "\n") + pick("\n", "")
	}
	for _, id := range []string{"c-s1", "c-s2", "c-s3", "claude-x", ".hidden"} {
		if r.IntN(2) == 0 {
			continue
		}
		cleared := map[string]any{}
		for k := r.IntN(4); k > 0; k-- {
			name := pick(append(names, "gone.json", "https://h/o/r/pulls/1")...)
			cleared[name] = r.Int64N(1000)
		}
		var state string
		switch r.IntN(8) {
		case 0:
			state = "{nope"
		case 1:
			state = `{"cleared":{"a.json":"soon"},"focus":{"team":"x"}}`
		case 2:
			state = `[1, 2]`
		case 3:
			state = `{"cleared": null, "z": 1}`
		default:
			c, _ := json.Marshal(cleared)
			state = fmt.Sprintf(`{ "focus" : {"team":"<b>&x"}, "cleared": %s, "n": 1.50, "e": "é" }`, c)
		}
		files["tmux-strip/"+id+".json"] = state
	}
	if r.IntN(10) == 0 {
		files = map[string]string{} // nothing to import
	}
	for _, b := range bases {
		for name, content := range files {
			p := filepath.Join(b, filepath.FromSlash(name))
			if err := os.MkdirAll(filepath.Dir(p), 0o700); err != nil {
				t.Fatal(err)
			}
			if err := os.WriteFile(p, []byte(content), 0o600); err != nil {
				t.Fatal(err)
			}
		}
	}
	var c ImportCase
	for k := r.IntN(3); k > 0; k-- {
		n := note()
		if n.Session == "" {
			n.Session = "s1"
		}
		if n.URL == "" {
			n.URL = "https://h/o/r/pulls/1"
		}
		c.Seeds = append(c.Seeds, Op{Op: pick("note", "save"), Note: n, Session: n.Session, Text: `{"seeded":1}`})
	}
	return c
}

func exists(p string) bool {
	_, err := os.Stat(p)
	return err == nil
}

func TestCompareImport(t *testing.T) {
	dir := os.Getenv("CMP_DIR")
	if os.Getenv("CMP_IMPORT") == "" || dir == "" {
		t.Skip("CMP_IMPORT writes and imports the old folders' cases")
	}
	root := filepath.Join(dir, "import")
	os.RemoveAll(root)
	r := mrand.New(mrand.NewPCG(102, 37))
	var cases []ImportCase
	var answers [][]string
	for i := range 300 {
		caseDir := filepath.Join(root, fmt.Sprint(i))
		goBase, rustBase := filepath.Join(caseDir, "go"), filepath.Join(caseDir, "rust")
		if err := os.MkdirAll(caseDir, 0o700); err != nil {
			t.Fatal(err)
		}
		c := genImport(t, r, []string{goBase, rustBase})
		cases = append(cases, c)
		s, err := stripstore.Open(filepath.Join(caseDir, "go.db"))
		if err != nil {
			t.Fatal(err)
		}
		for _, op := range c.Seeds {
			apply(s, op)
		}
		err = s.Import(goBase)
		a := append([]string{errText(err)}, view(s)...)
		a = append(a, fmt.Sprint(exists(filepath.Join(goBase, "pr-strip")), exists(filepath.Join(goBase, "tmux-strip"))))
		s.Close()
		answers = append(answers, a)
	}
	write(t, filepath.Join(dir, "import-cases.json"), cases)
	write(t, filepath.Join(dir, "go-import.json"), answers)
	t.Logf("%d cases imported", len(cases))
}
