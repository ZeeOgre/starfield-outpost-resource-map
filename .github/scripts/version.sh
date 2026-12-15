#!/usr/bin/env bash
# The plugin version lives in one file: VERSION at the repository root (a.b.c, one line). CMake turns it into the version compiled into the plugin, package.ps1 names the zip
# from it, and the workflows and checks read it with the helpers below. Source this file: . .github/scripts/version.sh
#
# version_at REV   prints a.b.c as of a git revision (a commit, a branch, origin/main ...), or nothing when it cannot be found.
#                  Revisions from before VERSION existed kept the version in Pack(a, b, c, d) in src/main.cpp, so that is read as a fallback: a pull request is compared with the
#                  base branch, and the base branch may still be on the old layout.
# version_now      prints a.b.c from the VERSION file in the working tree, or nothing.

# the first "a.b.c" in the text on stdin, when the whole line is just that
_version_line() { tr -d '[:space:]' | grep -E '^[0-9]+\.[0-9]+\.[0-9]+$' || true; }
# the first Pack(a, b, c, d) with numbers: prints a.b.c
_version_from_pack() { sed -nE 's/.*Pack\( *([0-9]+), *([0-9]+), *([0-9]+), *[0-9]+ *\).*/\1.\2.\3/p' | head -n 1; }

version_at() {
	local rev="$1" v=""
	v="$(git show "${rev}:VERSION" 2>/dev/null | _version_line || true)"
	if [ -z "$v" ]; then v="$(git show "${rev}:src/main.cpp" 2>/dev/null | _version_from_pack || true)"; fi
	printf '%s\n' "$v"
}

version_now() {
	if [ -f VERSION ]; then _version_line < VERSION; fi
}
