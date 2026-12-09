#!/usr/bin/env bash
# The project's binary cache: signed armv7l substitutes, kept as GitHub release assets, for what no public cache
# builds (cache.nixos.org has no armv7l packages at all). Adapted from WPE-Node's scripts (MIT).
#
#   scripts/nix-cache.sh publish INSTALLABLE...   publish every path of their build closure no cache has yet
#   scripts/nix-cache.sh prune INSTALLABLE...     delete what no path of their build closure uses any more
#
# A release holds at most 1000 files and each path takes two (narinfo and archive), so the cache is spread over
# release tags nix-cache-0 to nix-cache-3 by the first character of each path's hash; each tag's download URL,
# https://github.com/<repo>/releases/download/nix-cache-N, is one substituter (see nixConfig in flake.nix).
#
# publish needs NIX_CACHE_KEY_FILE, the secret signing key, and a trusted Nix user (for `nix store sign`); GH_TOKEN
# or a logged-in gh. RUN_DRY=1 writes the files to ./nix-cache (publish) or lists what would go (prune).
set -euo pipefail

if ! command -v jq >/dev/null || ! command -v zstd >/dev/null; then
    exec nix shell nixpkgs#jq nixpkgs#zstd --command "$0" "$@"
fi

command=${1:?usage: nix-cache.sh publish|prune INSTALLABLE...}
shift
[ $# -gt 0 ] || { echo "no installables given" >&2; exit 2; }
repository=${GH_REPO:-BeatLink/glass-xe-nixos}
shards=4
alphabet=0123456789abcdfghijklmnpqrsvwxyz

shard_of() { # store path or hash -> tag
    local hash=${1##*/}
    local rest=${alphabet%%"${hash:0:1}"*}
    echo "nix-cache-$(( ${#rest} % shards ))"
}
url_of() { echo "https://github.com/$repository/releases/download/$1"; }

# Retries a gh call GitHub refused for going too fast.
retry() {
    local attempt
    for attempt in 1 2 3 4 5 6 7 8; do
        "$@" && return 0
        echo "refused (attempt $attempt), waiting" >&2
        sleep $((attempt * 60))
    done
    return 1
}

publish() {
    local derivations present built new path hash tag
    derivations=$(nix path-info --derivation "$@")
    # The outputs of every derivation in the build closure that this store has; a failed or stopped build simply
    # leaves some missing, and the next run picks up from what was published.
    mapfile -t present < <(nix-store --query --requisites --include-outputs $derivations | grep -v '\.drv$' \
        | while read -r path; do [ -e "$path" ] && echo "$path"; done)
    [ ${#present[@]} -gt 0 ] || { echo "nothing built"; return 0; }
    # Fixed-output paths (sources) can always be downloaded again.
    mapfile -t built < <(nix path-info --json --json-format 1 "${present[@]}" | jq -r 'to_entries[] | select(.value.ca == null) | .key')

    missing() {
        local hash=${1##*/}; hash=${hash%%-*}
        curl -sfI "https://cache.nixos.org/$hash.narinfo" >/dev/null && return
        curl -sfIL "$(url_of "$(shard_of "$hash")")/$hash.narinfo" >/dev/null && return
        echo "$1"
    }
    export -f missing shard_of url_of
    export repository shards alphabet
    mapfile -t new < <(printf '%s\n' "${built[@]}" | xargs -P 16 -I{} bash -c 'missing {}')
    echo "${#present[@]} paths in the build closure here, ${#new[@]} in no cache yet"
    [ ${#new[@]} -gt 0 ] || return 0

    local key_file=${NIX_CACHE_KEY_FILE:?set NIX_CACHE_KEY_FILE to the secret signing key}
    local key_name
    key_name=$(cut -d: -f1 "$key_file")
    work=$(mktemp -d)
    trap 'rm -rf "$work"' EXIT

    for path in "${new[@]}"; do
        hash=${path##*/}; hash=${hash%%-*}
        tag=$(shard_of "$hash")
        mkdir -p "$work/$tag"
        nix store sign --key-file "$key_file" "$path"
        nix store dump-path "$path" | zstd -T0 -q -"${NIX_CACHE_ZSTD_LEVEL:-12}" > "$work/archive.nar.zst"
        local info nar_hash file_hash
        info=$(nix path-info --json --json-format 1 --sigs "$path")
        nar_hash=$(nix hash convert --to nix32 "$(jq -r '.[].narHash' <<< "$info")")
        file_hash=$(nix hash file --type sha256 --base32 "$work/archive.nar.zst")
        # Archives are named by their own hash, so two runs publishing the same path never cross narinfos.
        mv "$work/archive.nar.zst" "$work/$tag/$file_hash.nar.zst"
        {
            echo "StorePath: $path"
            echo "URL: $file_hash.nar.zst"
            echo "Compression: zstd"
            echo "FileHash: sha256:$file_hash"
            echo "FileSize: $(stat -c %s "$work/$tag/$file_hash.nar.zst")"
            echo "NarHash: sha256:$nar_hash"
            jq -r '.[] | "NarSize: \(.narSize)",
                         "References: \(.references | map(split("/")[-1]) | sort | join(" "))",
                         (if .deriver then "Deriver: \(.deriver | split("/")[-1])" else empty end)' <<< "$info"
            jq -r --arg key "$key_name:" '.[].signatures[] | select(startswith($key)) | "Sig: \(.)"' <<< "$info"
        } > "$work/$tag/$hash.narinfo"
        grep -q "^Sig: $key_name:" "$work/$tag/$hash.narinfo" || { echo "$path was not signed with $key_name" >&2; exit 1; }
        echo "$path -> $tag"
    done

    if [ -n "${RUN_DRY:-}" ]; then
        mkdir -p nix-cache && cp -r "$work"/nix-cache-* nix-cache/
        echo "dry run: files in ./nix-cache, nothing uploaded"
        return 0
    fi

    for dir in "$work"/nix-cache-*; do
        tag=${dir##*/}
        printf 'StoreDir: /nix/store\nWantMassQuery: 1\nPriority: 50\n' > "$dir/nix-cache-info"
        # Stages run side by side, so another may create the release first.
        gh release view "$tag" --repo "$repository" >/dev/null 2>&1 \
            || gh release create "$tag" --repo "$repository" --latest=false --title "Nix binary cache: $tag" \
                --notes "Signed armv7l Nix substitutes for this flake. See nixConfig in flake.nix." \
            || gh release view "$tag" --repo "$repository" >/dev/null
        # Archives go up before the narinfos that name them, in small groups to stay within GitHub's limits.
        local group=() file
        for file in "$dir"/*.nar.zst "$dir"/*.narinfo "$dir/nix-cache-info"; do
            [ -e "$file" ] || continue
            group+=("$file")
            if [ ${#group[@]} -ge 20 ]; then
                retry gh release upload "$tag" --repo "$repository" --clobber "${group[@]}"; group=(); sleep 15
            fi
        done
        [ ${#group[@]} -eq 0 ] || retry gh release upload "$tag" --repo "$repository" --clobber "${group[@]}"
        echo "published to $(url_of "$tag")"
    done
}

prune() {
    local keep tag
    # The hash of every output in the build closure; everything those builds use is kept.
    keep=$(nix derivation show --recursive "$@" \
        | jq -r '(.derivations // .) | .[] | .outputs[] | .path // empty' | xargs -n1 basename | cut -d- -f1 | sort -u)
    [ "$(wc -l <<< "$keep")" -gt 10 ] || { echo "the build closure looks empty; not pruning" >&2; exit 1; }
    local day_ago
    day_ago=$(date -u -d '1 day ago' +%Y-%m-%dT%H:%M:%SZ)

    for ((n = 0; n < shards; n++)); do
        tag=nix-cache-$n
        local release_id assets
        release_id=$(gh api "repos/$repository/releases/tags/$tag" --jq .id 2>/dev/null) || continue
        assets=$(gh api --paginate "repos/$repository/releases/$release_id/assets?per_page=100" \
            --jq '.[] | "\(.id) \(.name) \(.created_at)"')
        local stale=() kept=() id name created
        while read -r id name _; do
            [[ $name == *.narinfo ]] || continue
            if grep -qx "${name%.narinfo}" <<< "$keep"; then kept+=("$name"); else stale+=("$id $name"); fi
        done <<< "$assets"
        # An archive goes with its stale narinfo; one no narinfo names goes once it is a day old (a run elsewhere may
        # have just uploaded it and not yet its narinfo).
        archives_of() { [ $# -eq 0 ] || printf '%s\n' "$@" | xargs -P 16 -I{} curl -sfL "$(url_of "$tag")/{}" | sed -n 's/^URL: //p' | sort -u; }
        local kept_archives stale_archives
        kept_archives=$(archives_of "${kept[@]}")
        stale_archives=$(archives_of $(printf '%s\n' "${stale[@]}" | cut -d' ' -f2))
        while read -r id name created; do
            [[ $name == *.nar.zst ]] || continue
            grep -qx "$name" <<< "$kept_archives" && continue
            if grep -qx "$name" <<< "$stale_archives" || [[ $created < $day_ago ]]; then stale+=("$id $name"); fi
        done <<< "$assets"
        echo "$tag: $(wc -l <<< "$assets") files, keeping ${#kept[@]} paths, ${#stale[@]} files to delete"
        [ ${#stale[@]} -gt 0 ] && [ -z "${RUN_DRY:-}" ] || continue
        local count=0 entry
        for entry in "${stale[@]}"; do
            retry gh api -X DELETE "repos/$repository/releases/assets/${entry%% *}" >/dev/null
            count=$((count + 1))
            [ $((count % 20)) -ne 0 ] || sleep 15
        done
    done
}

case $command in
    publish) publish "$@" ;;
    prune) prune "$@" ;;
    *) echo "unknown command $command" >&2; exit 2 ;;
esac
