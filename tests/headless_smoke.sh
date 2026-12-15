#!/usr/bin/env bash
set -euo pipefail

# An empty project starts with the engine's default scene.
project=$(mktemp -d "${TMPDIR:-/tmp}/nane-headless.XXXXXXXX")
trap 'rm -f -- "$project/project.naneproject.json"; rmdir -- "$project/assets" "$project"' EXIT
mkdir "$project/assets"
printf '%s\n' '{"format":"nane_project","version":1,"name":"Headless smoke"}' > "$project/project.naneproject.json"

unset DISPLAY WAYLAND_DISPLAY
export SDL_VIDEODRIVER=invalid VK_ICD_FILENAMES=/dev/null VK_DRIVER_FILES=/dev/null
output=$("$1" --project "$project" --ticks 120)
printf '%s\n' "$output"
grep -Fxq 'Simulated 120 ticks for Headless smoke' <<< "$output"
