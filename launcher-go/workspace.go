package main

import (
	"os"
	"path/filepath"
	"strings"

	"github.com/JulioCacko/The-Order-1886_pc/launcher-go/internal/pkgpath"
)

// The engineering workspace holds releases\, engineering\ (tools, save states) and versions\.
// Inside it the launcher finds everything itself, so a double click on the built exe works.
const (
	sourceTree  = "order1886-lab"
	playerState = "preview-837f238" // the owner's progress for the Development build
)

func isFile(path string) bool {
	info, err := os.Stat(path)
	return err == nil && info.Mode().IsRegular()
}

func isDir(path string) bool {
	info, err := os.Stat(path)
	return err == nil && info.IsDir()
}

func hasWorker(folder string) bool {
	return isFile(filepath.Join(folder, filepath.FromSlash(pkgpath.Worker()))) ||
		isFile(filepath.Join(folder, "launcher", "order1886_worker.py"))
}

// findRoot returns the folder at or above start that can run a worker: the folder itself for a
// portable package, or the source tree for an exe in launcher-go\build\bin or at the workspace
// top. It returns start when there is none, which reports the missing worker as before.
func findRoot(start string) string {
	for folder := start; ; folder = filepath.Dir(folder) {
		if hasWorker(folder) {
			return folder
		}
		if tree := filepath.Join(folder, "versions", sourceTree); hasWorker(tree) {
			return tree
		}
		if folder == filepath.Dir(folder) {
			return start
		}
	}
}

// findWorkspace returns "" outside an engineering workspace.
func findWorkspace(root string) string {
	for folder := root; ; folder = filepath.Dir(folder) {
		if isDir(filepath.Join(folder, "releases")) && isDir(filepath.Join(folder, "engineering")) {
			return folder
		}
		if folder == filepath.Dir(folder) {
			return ""
		}
	}
}

// developmentEnvironment repeats what engineering\runs\preview-837f238\Play-Preview.cmd sets,
// so the Development build finds its MSYS2 libraries and reuses the same driver shader cache.
func developmentEnvironment(workspace string) map[string]string {
	engineering := filepath.Join(workspace, "engineering")
	msys := filepath.Join(engineering, "tools", "msys64")
	temporary := filepath.Join(workspace, "tmp")
	values := map[string]string{
		"MSYS2_ROOT": msys,
		"PATH": strings.Join([]string{filepath.Join(msys, "ucrt64", "bin"), filepath.Join(msys, "clang64", "bin"),
			os.Getenv("PATH")}, string(os.PathListSeparator)),
		"PYTHONDONTWRITEBYTECODE":             "1",
		"__GL_SHADER_DISK_CACHE":              "1",
		"__GL_SHADER_DISK_CACHE_PATH":         filepath.Join(engineering, "runs", playerState, "driver"),
		"__GL_SHADER_DISK_CACHE_SKIP_CLEANUP": "1",
	}
	if isDir(temporary) {
		values["TEMP"], values["TMP"], values["TMPDIR"] = temporary, temporary, temporary
	}
	return values
}

func workspacePython(workspace string) string {
	python := filepath.Join(workspace, "engineering", "tools", "python", "Scripts", "python.exe")
	if isFile(python) {
		return python
	}
	return ""
}

func workspaceState(workspace string) string {
	return filepath.Join(workspace, "engineering", "runs", "states", playerState)
}
