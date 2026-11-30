package stripstore

import (
	"bufio"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strings"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// Import takes in the folders this store replaces, then removes them. Links, history
// and dismissals come over. A finished PR's state does too, since it can't change; any
// other is marked stale, because a saved "awaiting" from a session that stopped was
// usually long out of date (293 of 295, AHT-37). A record with no session has no
// reader. It runs whenever a folder exists, so a tool still writing the old way during
// a release is picked up by the next start.
func (s *Store) Import(base string) error {
	prDir, stripDir := filepath.Join(base, "pr-strip"), filepath.Join(base, "tmux-strip")
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.db.Begin()
	if err != nil {
		return err
	}
	defer tx.Rollback()

	urls := map[string]string{}
	added := map[string]*row{}
	files, _ := filepath.Glob(filepath.Join(prDir, "*.json"))
	for _, f := range files {
		var n records.Note
		data, err := os.ReadFile(f)
		if err != nil || json.Unmarshal(data, &n) != nil || n.URL == "" {
			continue
		}
		urls[filepath.Base(f)] = n.URL
		key := n.Key()
		if n.Session == "" || s.prs[key] != nil || added[key] != nil {
			continue
		}
		r := &row{Note: n, stale: !n.Done(), links: map[string]string{n.Session: n.Pane}}
		r.Session, r.Pane = "", ""
		if err := writeRow(tx, r); err != nil {
			return err
		}
		if err := writeLink(tx, key, n.Session, n.Pane); err != nil {
			return err
		}
		added[key] = r
	}

	kept := map[string][]records.Note{}
	histories, _ := filepath.Glob(filepath.Join(prDir, "history", "*.jsonl"))
	for _, f := range histories {
		session := strings.TrimSuffix(filepath.Base(f), ".jsonl")
		if len(s.history[session]) > 0 {
			continue
		}
		list, err := readHistory(f)
		if err != nil {
			return err
		}
		if len(list) > historyKept {
			list = list[len(list)-historyKept:]
		}
		for i := range list {
			list[i].Session = session
			if err := writeHistory(tx, session, list[i]); err != nil {
				return err
			}
		}
		kept[session] = list
	}

	saved := map[string]conversation{}
	states, _ := filepath.Glob(filepath.Join(stripDir, "*.json"))
	for _, f := range states {
		id := strings.TrimSuffix(filepath.Base(f), ".json")
		if strings.HasPrefix(id, ".") || s.conversations[id].version != 0 {
			continue
		}
		state, err := os.ReadFile(f)
		if err != nil {
			return err
		}
		if !json.Valid(state) {
			continue
		}
		if state, err = namedByURL(state, urls); err != nil {
			return fmt.Errorf("%s: %w", f, err)
		}
		c := conversation{1, state}
		if _, err := tx.Exec(`INSERT INTO conversations (id, version, state) VALUES (?, ?, ?)`, id, c.version, c.state); err != nil {
			return err
		}
		saved[id] = c
	}

	if err := tx.Commit(); err != nil {
		return err
	}
	for key, r := range added {
		s.prs[key] = r
	}
	for session, list := range kept {
		s.history[session] = list
	}
	for id, c := range saved {
		s.conversations[id] = c
	}
	if err := os.RemoveAll(prDir); err != nil {
		return err
	}
	return os.RemoveAll(stripDir)
}

func readHistory(path string) ([]records.Note, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	var list []records.Note
	scanner := bufio.NewScanner(f)
	scanner.Buffer(make([]byte, 0, 64*1024), 1024*1024)
	for scanner.Scan() {
		var n records.Note
		if json.Unmarshal(scanner.Bytes(), &n) == nil && n.URL != "" {
			list = append(list, n)
		}
	}
	return list, scanner.Err()
}

// namedByURL rewrites dismissals keyed by record file to key by URL.
func namedByURL(state []byte, urls map[string]string) ([]byte, error) {
	var fields map[string]json.RawMessage
	if err := json.Unmarshal(state, &fields); err != nil {
		return nil, err
	}
	var cleared map[string]int64
	if raw := fields["cleared"]; raw == nil || json.Unmarshal(raw, &cleared) != nil {
		return state, nil
	}
	for name, at := range cleared {
		if url := urls[name]; url != "" {
			delete(cleared, name)
			cleared[url] = max(cleared[url], at)
		}
	}
	raw, err := json.Marshal(cleared)
	if err != nil {
		return nil, err
	}
	fields["cleared"] = raw
	return json.Marshal(fields)
}
