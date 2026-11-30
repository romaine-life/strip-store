package stripstore

import (
	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// stageTimes is what a PR's stages column holds.
type stageTimes struct {
	CIStarted      int64  `json:"ciStarted,omitempty"`
	CIFinished     int64  `json:"ciFinished,omitempty"`
	Merge          string `json:"merge,omitempty"`
	Release        string `json:"release,omitempty"`
	ReleaseStarted int64  `json:"releaseStarted,omitempty"`
	Released       int64  `json:"released,omitempty"`
	ReleaseRun     string `json:"releaseRun,omitempty"`
}

func stagesOf(n records.Note) stageTimes {
	return stageTimes{n.CIStarted, n.CIFinished, n.Merge, n.Release, n.ReleaseStarted, n.Released, n.ReleaseRun}
}

func (st stageTimes) put(n *records.Note) {
	n.CIStarted, n.CIFinished, n.Merge, n.Release, n.ReleaseStarted, n.Released, n.ReleaseRun =
		st.CIStarted, st.CIFinished, st.Merge, st.Release, st.ReleaseStarted, st.Released, st.ReleaseRun
}
