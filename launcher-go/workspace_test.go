package main

import (
	"os"
	"path/filepath"
	"testing"
)

func TestFindsTheSourceTreeFromTheExeAndTheWorkspaceTop(t *testing.T) {
	top := t.TempDir()
	tree := filepath.Join(top, "versions", sourceTree)
	exe := filepath.Join(tree, "launcher-go", "build", "bin")
	for _, folder := range []string{exe, filepath.Join(tree, "launcher"), filepath.Join(top, "releases"), filepath.Join(top, "engineering")} {
		if err := os.MkdirAll(folder, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	if err := os.WriteFile(filepath.Join(tree, "launcher", "order1886_worker.py"), nil, 0o644); err != nil {
		t.Fatal(err)
	}
	for _, start := range []string{exe, top, filepath.Join(top, "releases")} {
		if found := findRoot(start); found != tree {
			t.Errorf("findRoot(%s) = %s", start, found)
		}
	}
	if found := findWorkspace(tree); found != top {
		t.Errorf("findWorkspace = %s", found)
	}
}

func TestGPUReadingKeepsUnreportedValuesNull(t *testing.T) {
	reading, err := parseGPU("45, 8123, 16303, 2730, [N/A], 61\n")
	if err != nil {
		t.Fatal(err)
	}
	if reading.Load == nil || *reading.Load != 45 || reading.Power != nil || *reading.Temperature != 61 {
		t.Errorf("unexpected reading %+v", reading)
	}
	if _, err = parseGPU("No devices were found"); err == nil {
		t.Error("expected an error")
	}
}
