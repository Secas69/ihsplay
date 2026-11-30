#!/usr/bin/env bash
#
# Rewrites a webOS Homebrew manifest so it points at a GitHub release of this
# repository, and generates the "apps.json" index used by Homebrew Channel
# (Settings -> Add repository).
#
# Usage:
#   create_repository.sh OWNER/REPOSITORY TAG MANIFEST IPK OUTPUT [DESCRIPTION]
#
# IPK may be a path or a glob (quote it so the shell does not expand it first).
#
set -euo pipefail

if [ "$#" -lt 5 ] || [ "$#" -gt 6 ]; then
    echo "Usage: $0 OWNER/REPOSITORY TAG MANIFEST IPK OUTPUT [DESCRIPTION]" >&2
    exit 2
fi

repository="$1"
tag="$2"
manifest_path="$3"
ipk_argument="$4"
output_path="$5"
description="${6:-Steam Remote Play client for webOS TV}"

if ! command -v jq >/dev/null 2>&1; then
    echo "jq is required" >&2
    exit 1
fi

if [ ! -f "$manifest_path" ]; then
    echo "Manifest not found: $manifest_path" >&2
    exit 1
fi

# Resolve the ipk path, allowing the caller to pass an unexpanded glob.
ipk_path=""
ipk_matches=0
for candidate in $ipk_argument; do
    if [ -f "$candidate" ]; then
        ipk_path="$candidate"
        ipk_matches=$((ipk_matches + 1))
    fi
done

if [ "$ipk_matches" -ne 1 ]; then
    echo "Expected exactly one ipk for '$ipk_argument', found $ipk_matches" >&2
    exit 1
fi

ipk_name=$(basename "$ipk_path")
release_base="https://github.com/${repository}/releases/download/${tag}"
source_url="https://github.com/${repository}"
icon_url="https://raw.githubusercontent.com/${repository}/${tag}/deploy/webos/largeIcon.png"
ipk_url="${release_base}/${ipk_name}"

# Point the manifest at this repository's release asset instead of the URLs
# that are hardcoded in cmake/AresPackage.cmake.
manifest_tmp="${manifest_path}.tmp"
trap 'rm -f "$manifest_tmp"' EXIT
jq \
    --arg source_url "$source_url" \
    --arg ipk_url "$ipk_url" \
    --arg icon_url "$icon_url" \
    '.sourceUrl = $source_url | .ipkUrl = $ipk_url | .iconUri = $icon_url' \
    "$manifest_path" > "$manifest_tmp"
mv "$manifest_tmp" "$manifest_path"
trap - EXIT

package_id=$(jq -r '.id' "$manifest_path")
package_title=$(jq -r '.title' "$manifest_path")
manifest_name=$(basename "$manifest_path")

jq -n \
    --arg id "$package_id" \
    --arg title "$package_title" \
    --arg icon_url "$icon_url" \
    --arg manifest_url "${release_base}/${manifest_name}" \
    --arg description "$description" \
    '{packages: [{
        id: $id,
        title: $title,
        iconUri: $icon_url,
        manifestUrl: $manifest_url,
        shortDescription: $description
    }]}' > "$output_path"

echo "Manifest: $manifest_path"
echo "Index:    $output_path"
