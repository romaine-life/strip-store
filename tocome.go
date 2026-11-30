package stripstore

import (
	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// toCome is the steps the PR in r, viewed as n, has still to go through (ATC-223): the
// ones the last PR of its kind (a PR or a commit) delivered on its repo went through after
// the furthest n has reached, in the order they came, each with how long it usually takes.
// None for a PR delivered or closed, or on a repo nothing has been delivered on yet.
func (s *Store) toCome(r *row, n records.Note) []records.StepToCome {
	if n.Delivered || n.State == "closed" {
		return nil
	}
	var last *row
	for _, p := range s.prs {
		if p == r || p.Host != r.Host || p.Repo != r.Repo || p.Commit() != r.Commit() || !p.land || p.State != "merged" || !p.delivery.Done {
			continue
		}
		if last == nil || p.Merged > last.Merged {
			last = p
		}
	}
	if last == nil {
		return nil
	}
	return records.StepsToCome(n, r.delivery, s.noted(last), last.delivery, s.usual)
}
